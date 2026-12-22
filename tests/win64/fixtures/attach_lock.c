#include "api.h"

// The loader lock is held while a DLL entry point or TLS callback handles a
// new thread. That code may wait for a lock of the program. Its owner must
// still be able to call the system, or neither thread continues.
typedef struct { u64 storage[5]; } critical_section;
IMPORT void InitializeCriticalSection(critical_section*);
IMPORT void EnterCriticalSection(critical_section*);
IMPORT void LeaveCriticalSection(critical_section*);

typedef void (*TlsCallback)(void*,u32,void*);
static critical_section lock;
static handle inside;
static volatile u32 attached;
u32 _tls_index;
__attribute__((section(".tls"))) u32 initial[] = {1};

static void on_tls(void* image, u32 reason, void* reserved) {
    (void)image;
    (void)reserved;
    if (reason != 2) return; // DLL_THREAD_ATTACH
    SetEvent(inside);
    EnterCriticalSection(&lock);
    ++attached;
    LeaveCriticalSection(&lock);
}
static TlsCallback callbacks[] = {on_tls, 0};
const struct {
    u32* start;
    u32* end;
    u32* index;
    TlsCallback* callbacks;
    u32 zero, flags;
} _tls_used = {initial,initial+1,&_tls_index,callbacks,0,0x00300000};

static u32 worker(void* arg) { return attached == 1 ? (u32)(u64)arg : 0; }

unsigned entry(void) {
    u32 status = 0;
    InitializeCriticalSection(&lock);
    if (!(inside = CreateEventW(0,0,0,0))) return 1;
    EnterCriticalSection(&lock);
    handle thread = CreateThread(0,0,worker,(void*)77,0,0);
    if (!thread || WaitForSingleObject(inside,5000)) return 2;
    // The new thread is in its callback and waits for the lock.
    for (u32 i = 0; i < 100; ++i) {
        if (WaitForSingleObject(thread,1) != 258 || attached) return 3;
        SetLastError(i);
        if (GetLastError() != i) return 4;
    }
    LeaveCriticalSection(&lock);
    if (WaitForSingleObject(thread,5000) || !GetExitCodeThread(thread,&status) || status != 77) return 5;
    return PRINT("thread attach waits, the owner continues\n") ? 0 : 6;
}
