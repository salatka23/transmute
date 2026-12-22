// Rules of the synchronization services that programs rely on without saying
// so: abandoned mutexes, access rights, pseudo handles, slim locks that change
// threads, list depths, one-time initialization and timers of a queue.
#include "compat.h"
#pragma clang diagnostic ignored "-Wdeprecated-non-prototype"

typedef unsigned long long Va;
typedef Va (*Function)();
#define CHECK(c) do { if (!(c)) { printf("line %d: error %lu\n",__LINE__,GetLastError()); return 1; } } while (0)
static HMODULE kernel, native;
#define K(name) ((Function)GetProcAddress(kernel,#name))
#define T(name) ((Function)GetProcAddress(native,#name))
#define NONE ((void*)0)
#define FAILS(call,code) (K(SetLastError)(0), !(int)(call) && GetLastError() == (code))
#define WAIT_FAILS(call,code) (K(SetLastError)(0), (DWORD)(call) == 0xffffffff && GetLastError() == (code))

// ---- Mutexes ----
static HANDLE mutex, started, stop;
static DWORD WINAPI owner(void* result) {
    *(volatile DWORD*)result = (DWORD)WaitForSingleObject(mutex,INFINITE);
    K(SetEvent)(started);
    WaitForSingleObject(stop,INFINITE);
    return 0;
}
static int mutexes(void) {
    volatile DWORD first = 1, second = 1;
    mutex = (HANDLE)K(CreateMutexW)(NONE,0,NONE);
    started = (HANDLE)K(CreateEventW)(NONE,0,0,NONE);
    stop = (HANDLE)K(CreateEventW)(NONE,1,0,NONE);
    const HANDLE a = CreateThread(0,0,owner,(void*)&first,0,0);
    CHECK(WaitForSingleObject(started,10000) == 0 && first == 0);
    const HANDLE b = CreateThread(0,0,owner,(void*)&second,0,0);
    CHECK(WaitForSingleObject(started,100) == 258);
    // Only the waiting thread still refers to the mutex when its owner ends.
    CHECK(CloseHandle(mutex) && K(TerminateThread)(a,0));
    CHECK(WaitForSingleObject(started,10000) == 0 && second == 0x80);
    CHECK(K(SetEvent)(stop) && WaitForSingleObject(b,10000) == 0 && WaitForSingleObject(a,10000) == 0);

    const HANDLE named = (HANDLE)K(CreateMutexW)(NONE,1,L"SyncRulesMutex");
    CHECK(named && FAILS(K(OpenMutexW)(0x20000,0,NONE),87) && FAILS(K(OpenEventA)(0x20000,0,NONE),87));
    CHECK(FAILS(K(OpenMutexW)(0,0,L"SyncRulesMutex"),5) && FAILS(K(OpenMutexW)(2,0,L"SyncRulesMutex"),5));
    // GENERIC_EXECUTE lets a program wait; reading and writing do not.
    HANDLE other = (HANDLE)K(OpenMutexW)(0x20000000,0,L"SyncRulesMutex");
    CHECK(other && WaitForSingleObject(other,0) == 0 && CloseHandle(other));
    other = (HANDLE)K(OpenMutexW)(0xc0000000,0,L"SyncRulesMutex");
    CHECK(other && WAIT_FAILS(WaitForSingleObject(other,0),5) && K(ReleaseMutex)(other) && K(ReleaseMutex)(named));
    CHECK(FAILS(K(ReleaseMutex)(other),288));
    return 0;
}

// ---- Handles in waits ----
static int handles(void) {
    HANDLE list[2] = {started,(HANDLE)~0ull};
    CHECK(K(SetEvent)(started) && WaitForSingleObject((HANDLE)((Va)started|3),0) == 0 && WaitForSingleObject(started,0) == 258);
    CHECK(WaitForSingleObject((HANDLE)~0ull,0) == 258 && WaitForSingleObject((HANDLE)(~0ull-1),0) == 258);
    CHECK(WAIT_FAILS(K(WaitForMultipleObjects)(2,list,0,0),6));
    list[1] = (HANDLE)(~0ull-1);
    CHECK(WAIT_FAILS(K(WaitForMultipleObjects)(2,list,1,0),6));
    CHECK((DWORD)T(NtWaitForMultipleObjects)(2,list,1,0,NONE) == 0xc0000008);
    CHECK((DWORD)T(NtQueueApcThread)(~0ull-1,NONE,NONE,NONE,NONE) == 0);
    return 0;
}

// ---- Slim locks and critical sections ----
static Va slim;
static DWORD WINAPI let_go(void* shared) {
    if (shared) K(ReleaseSRWLockShared)(&slim);
    else K(ReleaseSRWLockExclusive)(&slim);
    return 0;
}
static int locks(void) {
    for (Va shared = 0; shared < 2; ++shared) {
        if (shared) K(AcquireSRWLockShared)(&slim); else K(AcquireSRWLockExclusive)(&slim);
        CHECK(slim & 1);
        CHECK(!(BYTE)K(TryAcquireSRWLockExclusive)(&slim) && !(BYTE)K(TryAcquireSRWLockShared)(&slim) == !shared);
        if (shared) K(ReleaseSRWLockShared)(&slim);
        CHECK(WaitForSingleObject(CreateThread(0,0,let_go,(void*)shared,0,0),10000) == 0);
        CHECK(!slim && (BYTE)K(TryAcquireSRWLockExclusive)(&slim) == 1);
        K(ReleaseSRWLockExclusive)(&slim);
    }
    slim = 1; // held, as far as the memory says
    K(ReleaseSRWLockExclusive)(&slim);
    CHECK(!slim);
    K(AcquireSRWLockExclusive)(&slim);
    slim = 0; // its memory became a new lock
    K(AcquireSRWLockExclusive)(&slim);
    K(ReleaseSRWLockExclusive)(&slim);
    CHECK(!slim);

    Va section[5];
    K(InitializeCriticalSection)(section);
    CHECK(section[0] == ~0ull && K(TryEnterCriticalSection)(section));
    K(LeaveCriticalSection)(section);
    K(DeleteCriticalSection)(section);
    CHECK(!section[0]);
    return 0;
}

// ---- Lists ----
static int lists(void) {
    _Alignas(16) Va head[2], items[3][2];
    memset(head,0xff,sizeof head);
    T(RtlInitializeSListHead)(head);
    CHECK((unsigned short)T(RtlQueryDepthSList)(head) == 0 && !T(RtlFirstEntrySList)(head));
    CHECK(!T(RtlInterlockedPushEntrySList)(head,items[0]));
    items[2][0] = (Va)items[1];
    CHECK(T(RtlInterlockedPushListSListEx)(head,items[2],items[1],42) == (Va)items[0]);
    // The depth is what the caller said, down to the last entry and beyond.
    CHECK((unsigned short)K(QueryDepthSList)(head) == 43 && K(InterlockedPopEntrySList)(head) == (Va)items[2]);
    CHECK(T(RtlInterlockedPopEntrySList)(head) == (Va)items[1] && K(InterlockedPopEntrySList)(head) == (Va)items[0]);
    CHECK((unsigned short)K(QueryDepthSList)(head) == 40 && !K(InterlockedPopEntrySList)(head));
    K(InterlockedPushEntrySList)(head,items[0]);
    CHECK(K(InterlockedFlushSList)(head) == (Va)items[0] && (unsigned short)K(QueryDepthSList)(head) == 0);
    return 0;
}

// ---- One-time initialization ----
static Va context;
static int WINAPI once(Va* word, void* parameter, Va* value) {
    return *word == 1 && value == &context && *value == 0x50 && parameter == &context && (*value += 16);
}
static int initialization(void) {
    Va word = 0;
    CHECK(FAILS(K(InitOnceComplete)(&word,4,NONE),31) && !word);
    context = 0x50;
    CHECK(K(InitOnceExecuteOnce)(&word,once,&context,&context) && word == 0x62 && context == 0x60);
    return 0;
}

// ---- Timers ----
static volatile LONG calls;
static HANDLE queue, timer;
static void WINAPI again(void* wait, BYTE expired) {
    // An expired one-shot timer cannot be started again.
    if (expired) K(ChangeTimerQueueTimer)(queue,timer,10,10);
    ++calls;
    K(SetEvent)(started);
    if (wait) K(Sleep)(300);
}
static int timers(void) {
    queue = (HANDLE)K(CreateTimerQueue)();
    CHECK(K(CreateTimerQueueTimer)(&timer,queue,again,NONE,30,0,0) && WaitForSingleObject(started,10000) == 0);
    K(Sleep)(100);
    // The handle names the timer, whichever queue the call names.
    CHECK(calls == 1 && K(ChangeTimerQueueTimer)(NONE,timer,0,0) && K(DeleteTimerQueueTimer)(NONE,timer,~0ull));
    CHECK(K(CreateTimerQueueTimer)(&timer,NONE,again,(void*)1,0,0,0) && WaitForSingleObject(started,10000) == 0);
    K(ResetEvent)(stop);
    CHECK(FAILS(K(DeleteTimerQueueTimer)(queue,timer,stop),997) && WaitForSingleObject(stop,0) == 258);
    CHECK(WaitForSingleObject(stop,10000) == 0 && calls == 2 && K(DeleteTimerQueueEx)(queue,~0ull));
    CHECK(FAILS(K(DeleteTimerQueueEx)(NONE,NONE),6));
    return 0;
}

int main(void) {
    kernel = GetModuleHandleA("kernel32.dll");
    native = GetModuleHandleA("ntdll.dll");
    if (mutexes() || handles() || locks() || lists() || initialization() || timers()) return 1;
    printf("sync rules ok\n");
    return 0;
}
