#pragma once
// Adapt only the STL-specific workload from threads.cpp. Use the same
// producers, sequences, iteration counts and output labels for comparison
// to the shared fixture. This exercises the Win32 primitives underlying
// those patterns, without claiming to have tested a C++ standard library.
static void test_std_sync() {
    CRITICAL_SECTION mutex;
    InitializeCriticalSection(&mutex);
    CONDITION_VARIABLE ready{};
    static int queue[2*20000];
    int head = 0, tail = 0;
    bool done = false;
    long long sum = 0, count = 0;
    HANDLE consumers[3];
    for (auto& t : consumers) {
        t = start_worker([&] {
            long long local_sum = 0, local_count = 0;
            EnterCriticalSection(&mutex);
            for (;;) {
                while (head == tail && !done) SleepConditionVariableCS(&ready, &mutex, INFINITE);
                if (head == tail) break;
                local_sum += queue[head++];
                local_count++;
                LeaveCriticalSection(&mutex);
                EnterCriticalSection(&mutex);
            }
            sum += local_sum;
            count += local_count;
            LeaveCriticalSection(&mutex);
        });
    }
    HANDLE producers[2];
    for (int p = 0; p < 2; ++p) {
        producers[p] = start_worker([&, p] {
            for (int i = 0; i < 20000; i++) {
                EnterCriticalSection(&mutex);
                queue[tail++] = i * 2 + p;
                LeaveCriticalSection(&mutex);
                WakeConditionVariable(&ready);
            }
        });
    }
    join_workers(producers);
    EnterCriticalSection(&mutex);
    done = true;
    LeaveCriticalSection(&mutex);
    WakeAllConditionVariable(&ready);
    join_workers(consumers);
    DeleteCriticalSection(&mutex);
    printf("std::condition_variable consumed=%lld sum=%lld\n", count, sum);

    CRITICAL_SECTION recursive;
    InitializeCriticalSection(&recursive);
    int depth = 0;
    auto recurse = [&](auto& call, int n) -> void {
        EnterCriticalSection(&recursive);
        depth++;
        if (n > 0) call(call, n - 1);
        LeaveCriticalSection(&recursive);
    };
    recurse(recurse, 10);
    DeleteCriticalSection(&recursive);
    HANDLE timed = CreateMutexW(nullptr, FALSE, nullptr);
    bool locked = WaitForSingleObject(timed, 10) == 0;
    if (locked) ReleaseMutex(timed);
    CloseHandle(timed);
    printf("recursive depth=%d timed try_lock=%d\n", depth, locked);

    SRWLOCK shared = SRWLOCK_INIT;
    long long value = 0;
    volatile LONG torn = 0;
    HANDLE threads[4];
    for (int i = 0; i < 2; i++) {
        threads[2*i] = start_worker([&] {
            for (int k = 0; k < 20000; k++) {
                AcquireSRWLockExclusive(&shared);
                value += 3;
                ReleaseSRWLockExclusive(&shared);
            }
        });
        threads[2*i+1] = start_worker([&] {
            for (int k = 0; k < 20000; k++) {
                AcquireSRWLockShared(&shared);
                if (value % 3 != 0) InterlockedIncrement(&torn);
                ReleaseSRWLockShared(&shared);
            }
        });
    }
    join_workers(threads);
    printf("shared_mutex value=%lld torn=%d\n", value, static_cast<int>(torn));

    INIT_ONCE once = INIT_ONCE_STATIC_INIT;
    LONG once_calls = 0;
    HANDLE once_threads[4];
    for (auto& t : once_threads) {
        t = start_worker([&] {
            InitOnceExecuteOnce(&once, [](PINIT_ONCE, PVOID arg, PVOID*) -> BOOL {
                InterlockedIncrement(static_cast<LONG*>(arg));
                return TRUE;
            }, &once_calls, nullptr);
        });
    }
    join_workers(once_threads);
    printf("call_once calls=%d\n", static_cast<int>(once_calls));

    DWORD main_id = GetCurrentThreadId();
    bool different = false;
    HANDLE worker = start_worker([&] { different = GetCurrentThreadId() != main_id; });
    WaitForSingleObject(worker, INFINITE);
    CloseHandle(worker);
    SYSTEM_INFO info{};
    GetSystemInfo(&info);
    printf("thread id differs=%d hardware_concurrency>0=%d\n", different, info.processors > 0);
}
