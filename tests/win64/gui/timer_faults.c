// DispatchMessage calls a TimerProc inside an exception handler: a fault in
// the callback ends the callback, its termination handlers run, and the
// program continues. SetUserObjectInformation(UOI_TIMERPROC_EXCEPTION_SUPPRESSION)
// with FALSE lets the exception through to the caller.
#include "api.h"

typedef struct { handle window; u32 id; u64 wp, lp; u32 time; int x, y; } message;
typedef void (*timer_proc)(handle,u32,u64,u32);
IMPORT u64 SetTimer(handle,u64,u32,timer_proc);
IMPORT int KillTimer(handle,u64);
IMPORT int GetMessageW(message*,handle,u32,u32);
IMPORT u64 DispatchMessageW(const message*);
IMPORT int SetUserObjectInformationW(handle,int,void*,u32);
unsigned long _exception_code(void);

static volatile int calls, cleanups;

static NOINLINE void deep(int level) {
    __try {
        if (level) deep(level - 1);
        else if (calls == 1) *(volatile int*)0 = 1;
        else RaiseException(0xe0001234, 0, 0, 0);
    } __finally { ++cleanups; }
}
static void __stdcall tick(handle w, u32 id, u64 timer, u32 now) {
    (void)w; (void)now;
    if (id != 0x113) return;
    KillTimer(0, timer);
    ++calls;
    deep(2);
    calls += 100; // not reached
}

static u64 once(void) {
    message m;
    if (!SetTimer(0, 0, 10, tick)) return 1;
    for (;;) {
        if (GetMessageW(&m, 0, 0, 0) <= 0) return 2;
        if (m.id == 0x113) return DispatchMessageW(&m);
    }
}

int entry(void) {
    u32 code = 0;
    int off = 0;
    volatile int handled = 0;
    if (once() || calls != 1 || cleanups != 3) return 1;       // an access violation
    if (once() || calls != 2 || cleanups != 6) return 2;       // a software exception
    if (SetUserObjectInformationW(GetCurrentProcess(), 7, &off, 2)) return 3;
    if (!SetUserObjectInformationW(GetCurrentProcess(), 7, &off, 4)) return 4;
    __try {
        once();
        handled = -1;
    } __except (code = _exception_code(), 1) { ++handled; }
    if (handled != 1 || code != 0xe0001234 || calls != 3 || cleanups != 9) return 5;
    return PRINT("timer faults OK\n") ? 0 : 99;
}
