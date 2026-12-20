#include "api.h"

IMPORT void observe_exit(u32 tls, void *token, u32 count);
IMPORT int atexit(void (*)(void));
IMPORT void exit(int);
IMPORT void _exit(int);
IMPORT void _Exit(int);
IMPORT int TerminateProcess(handle,u32);

static u32 slot;
static void *once;
static handle started, gate;

static void at_end(void) { PRINT("CRT atexit\n"); }

static void record(u32 count) {
    void *token=(void*)(u64)(GetCurrentThreadId()+0x1234);
    if (!TlsSetValue(slot,token)) ExitProcess(72);
    observe_exit(slot,token,count);
}
static int nested(void *data, void *arg, void **context) {
    ExitProcess(0x87654322);
}
static u32 worker(void *arg) {
    const u32 mode=(u32)(u64)arg;
    if (!mode) {
        SetEvent(started);
        WaitForSingleObject(gate,0xffffffff);
        PRINT("worker unexpectedly resumed\n");
        return 81;
    }
    if (mode==7) return 17;
    record(0);
    if (mode==1) ExitProcess(0x87654321);
    if (mode==2) InitOnceExecuteOnce(&once,nested,0,0);
    if (mode==3) _exit(0x87654323);
    if (mode==4) exit(0x87654324);
    if (mode==5) TerminateProcess(GetCurrentProcess(),0x87654325);
    if (mode==6) _Exit(0x87654326);
    PRINT("exit unexpectedly returned\n");
    return 82;
}

unsigned entry(u64 mode) {
    slot=TlsAlloc();
    started=CreateEventW(0,1,0,0);
    gate=CreateEventW(0,1,0,0);
    if (!started || !gate || slot==0xffffffff || atexit(at_end)) return 73;
    handle thread=CreateThread(0,0,worker,(void*)mode,0,0);
    if (!thread) return 74;
    if (!mode) {
        if (WaitForSingleObject(started,5000)) return 75;
        record(0);
        ExitProcess(0x87654320);
    }
    if (mode==2) {
        // No Win32 calls. A process exit must interrupt executing blocks too.
        for (;;) __asm__ volatile ("pause");
    }
    if (WaitForSingleObject(thread,5000)) return 76;
    if (mode!=7) return 77;
    u32 value;
    if (!GetExitCodeThread(thread,&value) || value!=17) return 78;
    record(1);
    return 0x87654327;
}
