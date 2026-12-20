#pragma once
#ifdef __cplusplus
extern "C" {
#endif

#define STILL_ACTIVE 259
#define CREATE_SUSPENDED 4
#define SRWLOCK_INIT { 0 }
#define INIT_ONCE_STATIC_INIT { 0 }
#define INIT_ONCE_CTX_RESERVED_BITS 2
#define TLS_OUT_OF_INDEXES 0xffffffffu
typedef struct { uintptr_t state[5]; } CRITICAL_SECTION;
typedef struct { uintptr_t state; } CONDITION_VARIABLE, SRWLOCK, INIT_ONCE, *PINIT_ONCE;
typedef struct {
    DWORD architecture, page_size;
    uintptr_t minimum, maximum, mask;
    DWORD processors, type, granularity;
    unsigned short level, revision;
} SYSTEM_INFO;
API uintptr_t _beginthreadex(void*,unsigned,unsigned (*)(void*),void*,unsigned,unsigned*);
API DWORD WaitForMultipleObjects(DWORD,const HANDLE*,BOOL,DWORD);
API BOOL InitializeCriticalSectionAndSpinCount(CRITICAL_SECTION*,DWORD);
API void InitializeCriticalSection(CRITICAL_SECTION*);
API void EnterCriticalSection(CRITICAL_SECTION*);
API void LeaveCriticalSection(CRITICAL_SECTION*);
API BOOL TryEnterCriticalSection(CRITICAL_SECTION*);
API void DeleteCriticalSection(CRITICAL_SECTION*);
API void AcquireSRWLockExclusive(SRWLOCK*);
API void ReleaseSRWLockExclusive(SRWLOCK*);
API void AcquireSRWLockShared(SRWLOCK*);
API void ReleaseSRWLockShared(SRWLOCK*);
API BOOLEAN TryAcquireSRWLockExclusive(SRWLOCK*);
API void InitializeConditionVariable(CONDITION_VARIABLE*);
API BOOL SleepConditionVariableCS(CONDITION_VARIABLE*,CRITICAL_SECTION*,DWORD);
API void WakeConditionVariable(CONDITION_VARIABLE*);
API void WakeAllConditionVariable(CONDITION_VARIABLE*);
API BOOL InitOnceExecuteOnce(PINIT_ONCE,BOOL(*)(PINIT_ONCE,void*,void**),void*,void**);
API HANDLE CreateEventW(void*,BOOL,BOOL,const WCHAR*);
API BOOL SetEvent(HANDLE);
API BOOL ResetEvent(HANDLE);
API HANDLE CreateSemaphoreW(void*,LONG,LONG,const WCHAR*);
API BOOL ReleaseSemaphore(HANDLE,LONG,LONG*);
API HANDLE CreateMutexW(void*,BOOL,const WCHAR*);
API BOOL ReleaseMutex(HANDLE);
API void WakeByAddressSingle(PVOID);
API BOOL WaitOnAddress(volatile void*,void*,size_t,DWORD);
API DWORD ResumeThread(HANDLE);
API void Sleep(DWORD);
API DWORD SleepEx(DWORD,BOOL);
API BOOL SwitchToThread(void);
API DWORD GetCurrentThreadId(void);
API void GetSystemInfo(SYSTEM_INFO*);
API DWORD TlsAlloc(void);
API BOOL TlsSetValue(DWORD,void*);
API void* TlsGetValue(DWORD);
API BOOL TlsFree(DWORD);
API DWORD FlsAlloc(void(*)(void*));
API BOOL FlsSetValue(DWORD,void*);
API void* FlsGetValue(DWORD);
API BOOL FlsFree(DWORD);
#ifdef __cplusplus
}

// Own a closure until the native Win32 worker invokes it on its guest stack.
// There is no dependency on a C++ library ABI or a host thread identifier.
inline void* operator new(size_t, void* p) { return p; }
template<class Function>
static HANDLE start_worker(Function callback) {
    auto* storage = new (malloc(sizeof(Function))) Function(callback);
    return CreateThread(nullptr, 0, [](void* arg) -> DWORD {
        auto* task = static_cast<Function*>(arg);
        (*task)();
        task->~Function();
        free(task);
        return 0;
    }, storage, 0, nullptr);
}
template<unsigned N>
static void join_workers(HANDLE (&group)[N]) {
    WaitForMultipleObjects(N, group, TRUE, INFINITE);
    for (auto handle : group) CloseHandle(handle);
}
#endif
