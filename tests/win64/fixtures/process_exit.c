#include "api.h"

IMPORT void observe_exit(u32 tls, void *token, u32 count);
IMPORT int atexit(void (*)(void));
IMPORT void exit(int);
IMPORT void _exit(int);
IMPORT void _Exit(int);
IMPORT int TerminateProcess(handle,u32);
IMPORT void observe_attaches(u32);
IMPORT __declspec(noreturn) void ExitThread(u32);
IMPORT __declspec(noreturn) void _endthreadex(u32);
IMPORT handle CreateMutexW(void*,int,const u16*);
IMPORT int ReleaseMutex(handle);
IMPORT int DuplicateHandle(handle,handle,handle,handle*,u32,int,u32);
IMPORT u32 GetThreadId(handle);

static u32 slot;
static void *once;
static handle started, gate, primary, owned;
static u32 primary_id;
static volatile u32 destructed;

static void cleanup(void *token) {
    if (GetCurrentThreadId()!=primary_id || token!=(void*)0x1234) ExitProcess(83);
    ++destructed;
}

static void at_end(void) { PRINT("CRT atexit\n"); }

static void record(u32 count) {
    void *token=(void*)(u64)(GetCurrentThreadId()+0x1234);
    if (!TlsSetValue(slot,token)) ExitProcess(72);
    observe_exit(slot,token,count);
}
static int nested(void *data, void *arg, void **context) {
    if (arg) ExitThread(0xf1234567);
    ExitProcess(0x87654322);
}
static u32 descendant(void *arg) {
    if (WaitForSingleObject((handle)arg,5000)) return 84;
    u32 status;
    if (!GetExitCodeThread((handle)arg,&status) || status!=0x42434445) return 85;
    record(2);
    PRINT("descendant survived\n");
    return 0x8765432c;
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
    if (mode>=8) {
        if (WaitForSingleObject(primary,5000) || GetThreadId(primary)!=primary_id) return 86;
        u32 code;
        if (!GetExitCodeThread(primary,&code) || code!=0xf1234567 || destructed!=1) return 87;
        if (WaitForSingleObject(owned,0)!=0x80 || !ReleaseMutex(owned)) return 88;
        if (!CloseHandle(primary) || !CloseHandle(owned)) return 89;
        PRINT("primary exited\n");
        if (mode==12) {
            handle current;
            if (!DuplicateHandle(GetCurrentProcess(),GetCurrentThread(),GetCurrentProcess(),&current,0,0,2))
                return 90;
            observe_attaches(2);
            if (!CreateThread(0,0,descendant,current,0,0)) return 91;
            return 0x42434445;
        }
        record(1);
        if (mode==8) ExitProcess(0x87654328);
        if (mode==9) return 0x87654329;
        if (mode==13) return 0x8765432d;
        ExitThread(0x8765432a);
    }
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
    if (mode==11) {
        observe_attaches(0);
        record(0);
        ExitThread(0x8765432b);
    }
    if (mode>=8) {
        primary_id=GetCurrentThreadId();
        owned=CreateMutexW(0,1,0);
        if (!owned || !FlsSetValue(FlsAlloc(cleanup),(void*)0x1234)) return 92;
        if (!DuplicateHandle(GetCurrentProcess(),GetCurrentThread(),GetCurrentProcess(),&primary,0,0,2))
            return 93;
    }
    handle thread=CreateThread(0,0,worker,(void*)mode,0,0);
    if (!thread) return 74;
    if (mode>=8) {
        // Closing the only external thread handle cannot terminate it.
        if (!CloseHandle(thread)) return 94;
        if (mode==9) _endthreadex(0xf1234567);
        if (mode==13) {
            InitOnceExecuteOnce(&once,nested,(void*)1,0);
            return 95;
        }
        ExitThread(0xf1234567);
    }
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
