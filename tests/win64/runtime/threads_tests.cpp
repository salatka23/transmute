#include "win64/runtime/threads.hpp"
#include "win64/abi/call.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

using namespace transmute::win64;

namespace {

using Word = std::uint32_t;
using Clock = std::chrono::steady_clock;
constexpr Va data = 0x100000;
constexpr Word infinite = 0xffffffff, timeout = 258;

void check(bool value, const char* message) {
    if (!value) throw std::runtime_error(message);
}

struct Harness {
    Memory memory;
    std::function<Word(Word, Va, Va)> body;
    ThreadApi::RunThread task;
    ThreadApi api{[this](Word id, Va pc, std::span<const Va> args) {
        if (task) return task(id, pc, args);
        check(args.size() == 1, "CreateThread argument count");
        return body(id, pc, args[0]);
    }};

    Harness() { memory.map(data, 4096, Read | Write); }
    Va operator()(std::string_view name, std::initializer_list<Va> args, Word error = 0) {
        Call call(memory, std::span(args.begin(), args.size()));
        check(ThreadApi::supports(name), "API missing from GetProcAddress");
        const auto result = api.dispatch(name, call);
        check(result.has_value(), "advertised thread API not recognized");
        if (error && call.error() != error)
            throw std::runtime_error(std::string(name) + " got error " + std::to_string(call.error()));
        return *result;
    }
    Va event() { return (*this)("CreateEventW", {0, 0, 0, 0}); }
    Va create(Va entry, Va arg = 0) { return (*this)("CreateThread", {0, 0, entry, arg, 0, 0}); }
    void wait(Va handle) { check(!(*this)("WaitForSingleObject", {handle, 3000}), "wait timed out"); }
    void signal(Va handle) { check((*this)("SetEvent", {handle}), "SetEvent"); }
    void close(Va handle) { check((*this)("CloseHandle", {handle}), "CloseHandle"); }
};

void asynchronous_io() {
    using Completion = std::function<void(unsigned,unsigned)>;
    Completion orphan;
    {
        Harness h;
        check(!h.api.io_apc(0,data) && !h.api.io_apc(1,0),"invalid asynchronous I/O request");
        std::vector<Completion> pending;
        for (unsigned i=0;i<16384;++i) {
            pending.push_back(h.api.io_apc(1,data));
            check(bool(pending.back()),"reserve callback slot");
        }
        check(!h.api.io_apc(1,data) && !h.api.queue_io_apc(1,0,0,data),"APC limit ignored reservations");
        pending.pop_back();
        check(bool(h.api.io_apc(1,data)),"abandoned request leaked its reservation");
        pending.clear();
        // Completion after issuer exit must never run on the submitting
        // host thread or be redirected to the main guest thread.
        h.body = [&](Word,Va,Va) {
            orphan=h.api.io_apc(1,data);
            return 0u;
        };
        auto worker=h.create(1);
        h.wait(worker);
        check(bool(orphan),"worker could not submit I/O");
        orphan(0,8);
        h.close(worker);
        check(h("SleepEx",{0,1})==0,"completion moved to unrelated thread");
        orphan=h.api.io_apc(1,data);
        auto copy=orphan;
        orphan(0,8);
        copy(995,0);
        // Only a single APC can be posted by a given request.
        for (unsigned i=1;i<16384;++i)
            check(h.api.queue_io_apc(1,0,0,data),"duplicate asynchronous completion");
        check(!h.api.queue_io_apc(1,0,0,data),"missing asynchronous completion");
        h.api.request_stop();
        check(!h.api.io_apc(1,data),"accepted I/O after shutdown");
    }
    orphan(995,0); // safe after the dispatcher's lifetime
}

void objects() {
    Harness h;
    constexpr char16_t name[] = u"local-event";
    h.memory.write(data, name);
    const auto manual = h("CreateEventW", {0, 1, 0, data});
    const auto duplicate = h("CreateEventW", {0, 0, 1, data}, 183);
    const auto opened = h("OpenEventW", {0x100002, 0, data}); // SYNCHRONIZE | EVENT_MODIFY_STATE
    check(manual && duplicate && opened && manual != duplicate &&
          !h("CreateMutexW", {0, 0, data}, 6), "named object or namespace collision");
    check(h("WaitForSingleObject", {manual, 0}) == timeout, "creation changed existing event");
    h.signal(duplicate);
    h.wait(manual);
    h.wait(opened);
    check(h("ResetEvent", {opened}) && h("WaitForSingleObject", {duplicate, 0}) == timeout, "manual reset");
    h.close(duplicate);
    h.close(manual);
    h.close(opened);
    check(!h("OpenEventW", {2, 0, data}, 2), "named event outlived last handle");

    const auto semaphore = h("CreateSemaphoreW", {0, 2, 5, 0});
    h.wait(semaphore);
    h.wait(semaphore);
    check(h("WaitForSingleObject", {semaphore, 0}) == timeout, "semaphore underflow");
    check(h("ReleaseSemaphore", {semaphore, 3, data}) && !h.memory.read<Word>(data) &&
          !h("ReleaseSemaphore", {semaphore, 5, 0}, 298), "semaphore previous count or over-release");
    h.close(semaphore);
    const auto mutex = h("CreateMutexW", {0, 1, 0});
    h.wait(mutex);
    check(h("ReleaseMutex", {mutex}) && h("ReleaseMutex", {mutex}) && !h("ReleaseMutex", {mutex}, 288),
          "recursive mutex ownership");
    h.close(mutex);

    const auto a = h.event(), b = h.event();
    h.memory.write(data, std::array<Va, 2>{a, b});
    h.signal(a);
    check(h("WaitForMultipleObjects", {2, data, 1, 0}) == timeout &&
          h("WaitForSingleObject", {a, 0}) == 0, "failed wait-all consumed an event");
    h.signal(b);
    h.signal(a);
    check(h("WaitForMultipleObjects", {2, data, 0, 0}) == 0 &&
          h("WaitForMultipleObjects", {2, data, 0, 0}) == 1, "wait-any ordering");
    h.close(a);
    h.close(b);
    check(h("WaitForSingleObject", {a, 0}, 6) == infinite, "closed handle");
    const std::array<Va, 2> foreign{0x60000, 0};
    Call call(h.memory, foreign);
    check(!h.api.dispatch("CloseHandle", call) && !h.api.dispatch("WaitForSingleObject", call),
          "stole a foreign handle");
}

void suspended() {
    Harness h;
    std::atomic<Word> seen{};
    h.body = [&](Word id, Va pc, Va arg) {
        check(id >= 2 && pc == 0x1234 && arg == 0x5678, "worker startup");
        seen = id;
        return 1234;
    };
    const auto thread = h("CreateThread", {0, 0, 0x1234, 0x5678, 4, data});
    check(thread >= 0x30000 && thread <= 0x3ffff && h("GetExitCodeThread", {thread, data + 8}) &&
          h.memory.read<Word>(data + 8) == 259, "suspended thread status");
    const auto start = Clock::now();
    check(h("WaitForSingleObject", {thread, 10}) == timeout &&
          Clock::now() - start >= std::chrono::milliseconds(8) && !seen, "suspended timeout");
    check(h("ResumeThread", {thread}) == 1 && h("ResumeThread", {thread}) == 0, "previous suspend count");
    h.wait(thread);
    check(seen == h.memory.read<Word>(data) && h("GetThreadId", {thread}) == seen &&
          h("GetExitCodeThread", {thread, data + 8}) && h.memory.read<Word>(data + 8) == 1234,
          "completed worker identity or exit");
    h.close(thread);
    h.api.join_all();
}

void workers() {
    Harness h;
    constexpr Va cs = data + 0x100;
    h("InitializeCriticalSectionAndSpinCount", {cs, 1000});
    const auto gate = h("CreateEventW", {0, 1, 0, 0});
    h.body = [&](Word, Va, Va arg) {
        h.wait(gate);
        Word sum = 0;
        for (Word i = 0; i < 100000; ++i) sum += (i ^ arg) & 255;
        for (Word i = 0; i < 1000; ++i) {
            h("EnterCriticalSection", {cs});
            check(h("TryEnterCriticalSection", {cs}), "critical section recursion");
            const auto prior = h.memory.read<Word>(data);
            h.memory.write(data, prior + 1);
            h("LeaveCriticalSection", {cs});
            h("LeaveCriticalSection", {cs});
        }
        return sum;
    };
    std::array<Va, 4> handles{};
    for (Va i = 0; i < handles.size(); ++i)
        handles[i] = h("_beginthreadex", {0, 0, 0x1000, i, 0, 0});
    h.memory.write(data + 32, handles);
    h.signal(gate);
    check(h("WaitForMultipleObjects", {handles.size(), data + 32, 1, 5000}) == 0 &&
          h.memory.read<Word>(data) == 4000, "critical section counter");
    for (const auto handle : handles) {
        check(h("GetExitCodeThread", {handle, data + 8}) && h.memory.read<Word>(data + 8) == 12742320,
              "threads corpus checksum");
        h.close(handle);
    }
    h("DeleteCriticalSection", {cs});
    h.close(gate);
    h.api.join_all();
}

void conditions() {
    Harness h;
    constexpr Va cs = data + 0x100, cv = data + 0x200, srw = data + 0x300;
    h("InitializeCriticalSection", {cs});
    h("InitializeConditionVariable", {cv});
    const auto ready = h.event(), finish = h.event();
    const auto abandoned = h("CreateMutexW", {0, 0, 0});
    h.body = [&](Word, Va, Va) {
        h("EnterCriticalSection", {cs});
        h.signal(ready);
        check(h("SleepConditionVariableCS", {cv, cs, 3000}), "condition variable wake");
        check(h.memory.read<Word>(data) == 42, "condition variable ordering");
        h("LeaveCriticalSection", {cs});
        h("AcquireSRWLockShared", {srw});
        h.signal(ready);
        h.wait(finish);
        h("ReleaseSRWLockShared", {srw});
        h.wait(abandoned);
        return 0;
    };
    const auto worker = h.create(1);
    h.wait(ready);
    h("EnterCriticalSection", {cs});
    h.memory.write(data, Word{42});
    h("WakeConditionVariable", {cv});
    h("LeaveCriticalSection", {cs});
    h.wait(ready);
    check(!h("TryAcquireSRWLockExclusive", {srw}) &&
          h("TryAcquireSRWLockShared", {srw}), "SRW readers");
    h("ReleaseSRWLockShared", {srw});
    h.signal(finish);
    h.wait(worker);
    check(h("WaitForSingleObject", {abandoned, 0}) == 0x80 &&
          h("ReleaseMutex", {abandoned}), "abandoned mutex transfer");
    check(h("TryAcquireSRWLockExclusive", {srw}), "SRW writer");
    check(!h("SleepConditionVariableSRW", {cv, srw, 0, 0}, 1460) &&
          !h("TryAcquireSRWLockShared", {srw}), "timeout reacquired SRW");
    h("ReleaseSRWLockExclusive", {srw});
    h.api.join_all();
}

void wait_address() {
    Harness h;
    check(!h("WaitOnAddress", {data, data + 8, 3, 0}, 87), "address size");
    check(!h("WaitOnAddress", {data, data + 8, 4, 0}, 1460), "address timeout");
    const auto next = h.event();
    h.body = [&](Word, Va, Va) {
        for (Word i = 1; i <= 100; ++i) {
            h("WakeByAddressSingle", {data}); // early wake with the old value
            h.memory.write(data, i);
            h("WakeByAddressSingle", {data});
            h.wait(next);
        }
        return 0;
    };
    const auto worker = h.create(1);
    Word sum = 0;
    for (Word i = 1; i <= 100; ++i) {
        // An early or delayed wake from the previous round can arrive after
        // the next comparison. As in the corpus, always recheck the value.
        while (!h.memory.read<Word>(data))
            check(h("WaitOnAddress", {data, data + 8, 4, 3000}), "address wakeup");
        check(h.memory.read<Word>(data) == i, "address wait round");
        sum += h.memory.read<Word>(data);
        h.memory.write(data, Word{0});
        h.signal(next);
    }
    h.wait(worker);
    check(sum == 5050, "address wait corpus checksum");
    h.api.join_all();
}

void pool() {
    Harness h;
    const auto gate = h("CreateEventW", {0, 1, 0, 0});
    const auto entered = h("CreateSemaphoreW", {0, 0, 16, 0});
    const auto done = h.event();
    // A pool of four threads, named by a version 1 callback environment.
    const auto four = h("CreateThreadpool", {0});
    h("SetThreadpoolThreadMaximum", {four, 4});
    constexpr Va environment = data + 0x200;
    h.memory.write(environment, 1u);
    h.memory.write<Va>(environment + 8, four);
    const auto work = h("CreateThreadpoolWork", {1, 0x1234, environment});
    const auto canceled = h("CreateThreadpoolWork", {2, 0x5678, environment});
    std::atomic<unsigned> blockers{}, started{}, timers{}, waits{}, result{};
    check(!h("CreateThreadpoolWork", {0, 0, 0}, 87), "null pool callback");
    check(!h("CreateThreadpoolTimer", {1, 0, 1}, 998), "unreadable callback environment");
    h.memory.write<Word>(data, 2);
    check(!h("CreateThreadpoolTimer", {1, 0, data}, 87), "unknown callback environment version");
    h.task = [&](Word id, Va pc, std::span<const Va> args) -> Word {
        check(id > 1, "pool work executed on submitter");
        if (pc == 1) {
            check(args.size() == 3 && args[0] && args[1] == 0x1234 && args[2] == work, "work ABI");
            h("ReleaseSemaphore", {entered, 1, 0});
            h.wait(gate);
            ++blockers;
        } else if (pc == 2) {
            check(args.size() == 3 && args[1] == 0x5678 && args[2] == canceled, "queued ABI");
            ++started;
        } else if (pc == 3) {
            check(args.size() == 3 && args[0] && args[1] == 13 && args[2], "timer ABI");
            ++timers;
            h.signal(done);
        } else if (pc == 4) {
            check(args.size() == 4 && args[0] && args[1] == 14 && args[2], "wait ABI");
            ++waits;
            result = static_cast<unsigned>(args[3]);
            h.signal(done);
        } else if (pc == 5) {
            check(args.size() == 2 && args[0] == 15 && !args[1], "registered wait ABI");
            h("ReleaseSemaphore", {entered, 1, 0});
            h.wait(gate);
        } else throw std::runtime_error("unexpected pool callback");
        return 0;
    };

    // Occupy all four threads, then cancel a separate target while its work
    // is still queued. No sleep or ordering assumption about callback starts.
    for (unsigned i = 0; i < 4; ++i) h("SubmitThreadpoolWork", {work});
    for (unsigned i = 0; i < 4; ++i) h.wait(entered);
    for (unsigned i = 0; i < 16; ++i) h("SubmitThreadpoolWork", {canceled});
    h("WaitForThreadpoolWorkCallbacks", {canceled, 1});
    h.signal(gate);
    h("WaitForThreadpoolWorkCallbacks", {work, 0});
    check(blockers == 4 && !started, "cancel pending without canceling running work");
    h("SubmitThreadpoolWork", {canceled});
    h("WaitForThreadpoolWorkCallbacks", {canceled, 0});
    check(started == 1, "work object not reusable after cancellation");
    h("CloseThreadpoolWork", {work});
    h("CloseThreadpoolWork", {canceled});
    h("SubmitThreadpoolWork", {work}, 6);
    h("CloseThreadpool", {four});

    const auto timer = h("CreateThreadpoolTimer", {3, 13, 0});
    h.memory.write<Va>(data, Va{1} << 63);
    h("SetThreadpoolTimer", {timer, data, 0, 0});
    check(h("IsThreadpoolTimerSet", {timer}), "large negative FILETIME");
    h("SetThreadpoolTimer", {timer, 0, 0, 0});
    check(!h("IsThreadpoolTimerSet", {timer}) && !timers, "cancel timer");
    h.memory.write<Va>(data, 0); // absolute FILETIME 1601 is in the past
    h("SetThreadpoolTimer", {timer, data, 0, 0});
    h.wait(done);
    h("WaitForThreadpoolTimerCallbacks", {timer, 0});
    check(timers == 1, "absolute FILETIME expired exactly once");
    h("CloseThreadpoolTimer", {timer});

    const auto wait = h("CreateThreadpoolWait", {4, 14, 0});
    const auto first = h.event(), second = h.event();
    h("SetThreadpoolWait", {wait, first, 0});
    h("SetThreadpoolWait", {wait, second, 0});
    h.signal(first);
    h.signal(second);
    h.wait(done);
    h("WaitForThreadpoolWaitCallbacks", {wait, 0});
    check(waits == 1 && result == 0 && !h("WaitForSingleObject", {first, 0}) &&
          h("WaitForSingleObject", {second, 0}) == timeout, "wait trigger replacement");
    h("SetThreadpoolWait", {wait, second, data});
    h.wait(done);
    h("WaitForThreadpoolWaitCallbacks", {wait, 0});
    check(waits == 2 && result == timeout, "timer wait result");
    h("CloseThreadpoolWait", {wait});

    h("ResetEvent", {gate});
    check(h("RegisterWaitForSingleObject", {data, first, 5, 15, infinite, 8}), "register wait");
    const auto registered = h.memory.read<Va>(data);
    h.signal(first);
    h.wait(entered);
    check(h("UnregisterWaitEx", {registered, done}), "asynchronous unregister");
    check(h("WaitForSingleObject", {done, 0}) == timeout, "completion signaled before callback returned");
    h.signal(gate);
    h.wait(done);
    check(!h("UnregisterWait", {registered}, 6), "stale wait token");
    const auto queue = h("CreateTimerQueue", {});
    check(h("CreateTimerQueueTimer", {data, queue, 3, 13, infinite, 0, 8}), "queue timer");
    check(h("DeleteTimerQueueEx", {queue, ~Va{}}), "delete pending queue");
    check(!h("DeleteTimerQueueTimer", {queue, h.memory.read<Va>(data), ~Va{}}, 6), "retired queue timer");
    h.api.request_stop();
    h.api.join_all();
}

void waitable_timers() {
    using namespace std::chrono;
    Harness h;
    const auto timer=h("CreateWaitableTimerExW",{0,0,2,0x1f0003});
    check(timer && h("WaitForSingleObject",{timer,0})==timeout,"inactive timer");
    // Replacing a deadline must not leave the old scheduled signal behind.
    h.memory.write<std::int64_t>(data,-5000);
    check(h("SetWaitableTimer",{timer,data,0,0,0,0}),"set short timer");
    h.memory.write<Va>(data,Va{1}<<63);
    check(h("SetWaitableTimer",{timer,data,0,0,0,0}),"max relative deadline");
    check(h("WaitForSingleObject",{timer,3})==timeout,"replaced deadline fired");
    const auto start=Clock::now();
    for (unsigned i=0;i<5;++i) {
        h.memory.write<std::int64_t>(data,-50000);
        check(h("SetWaitableTimer",{timer,data,0,0,0,0}),"set relative deadline");
        h.wait(timer);
        check(h("WaitForSingleObject",{timer,0})==timeout,"synchronization timer reset");
    }
    const auto elapsed=Clock::now()-start;
    check(elapsed>=milliseconds(25),"timer fired early");
    std::cout << "five 5 ms waitable timers completed in "
              << duration<double,std::milli>(elapsed).count() << " ms\n";
    h.memory.write<Va>(data,1);
    check(h("SetWaitableTimer",{timer,data,0,0,0,1},50),"non-waking timer");
    check(h("CancelWaitableTimer",{timer}),"cancel signaled timer");
    check(!h("WaitForSingleObject",{timer,0}),"cancel cleared signal");
    h.close(timer);
    // Shutdown must interrupt a timer whose next expiration is hours away.
    const auto later=h("CreateWaitableTimerW",{0,1,0});
    h.memory.write<std::int64_t>(data,-864000000000ll);
    check(h("SetWaitableTimer",{later,data,0,0,0,0}),"long deadline");
}

void shutdown() {
    Harness h;
    const auto gate = h.event(), ready = h.event();
    h.body = [&](Word, Va, Va) {
        h.signal(ready);
        h("WaitForSingleObject", {gate, infinite});
        return 123;
    };
    const auto worker = h.create(1);
    h.wait(ready);
    h.close(worker); // Closing a handle does not stop the native worker.
    h.api.request_stop();
    h.api.join_all();

    Harness broken;
    broken.body = [](Word, Va, Va) -> Word { throw std::runtime_error("worker exception"); };
    broken.create(1);
    try {
        broken.api.join_all();
    } catch (const std::runtime_error& e) {
        check(std::string_view(e.what()) == "worker exception", "wrong worker exception");
        return;
    }
    throw std::runtime_error("worker failure was silently swallowed");
}

} // namespace

int main() try {
    const auto start = Clock::now();
    objects();
    asynchronous_io();
    suspended();
    workers();
    conditions();
    wait_address();
    pool();
    waitable_timers();
    shutdown();
    std::cout << "thread, synchronization and shutdown tests passed in "
              << std::chrono::duration<double, std::milli>(Clock::now() - start).count() << " ms\n";
    return 0;
} catch (const std::exception& e) {
    std::cerr << "threads test failed: " << e.what() << '\n';
    return 1;
}
