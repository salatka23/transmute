#include "api.h"

IMPORT u32 GetCurrentProcessId(void);
IMPORT handle CreateWindowExW(u32,const u16*,const u16*,u32,int,int,int,int,handle,handle,handle,handle);
IMPORT int DestroyWindow(handle);
IMPORT u32 GetWindowThreadProcessId(handle,u32*);
IMPORT int EnumThreadWindows(u32,int (*)(handle,u64),u64);

static handle owner,owned,child,ready,resume;
static u32 pid,tid,seen;

static int identity(handle w) {
    struct { u32 output,guard; } info={0,0x76543210};
    return GetWindowThreadProcessId(w,&info.output)==tid && info.output==pid &&
        info.guard==0x76543210 && GetWindowThreadProcessId(w,0)==tid;
}

static int stale(handle w) {
    u32 output=0x5a5a1234;
    SetLastError(0);
    return !GetWindowThreadProcessId(w,&output) && output==0x5a5a1234 && GetLastError()==1400;
}

static int visit(handle w,u64 marker) {
    if (marker!=0x1020304050607080ull || !identity(w)) return 0;
    seen|=w==owner ? 1 : w==owned ? 2 : 4;
    return 1;
}

static u32 observer(void* unused) {
    (void)unused;
    int ok=GetCurrentThreadId()!=tid && GetCurrentProcessId()==pid &&
        identity(child) && identity(owned) && identity(owner) && stale(0);
    if (!SetEvent(ready) || WaitForSingleObject(resume,5000)) return 2;
    return ok && stale(child) && stale(owned) && identity(owner) ? 0 : 1;
}

int entry(void) {
    handle app=GetModuleHandleW(0);
    pid=GetCurrentProcessId();
    tid=GetCurrentThreadId();
    if (!pid || !tid || !stale((handle)0x77777777)) return 1;
    owner=CreateWindowExW(0,W("Static"),0,0x80000000,0,0,64,64,0,0,app,0);
    owned=CreateWindowExW(0,W("Static"),0,0x80000000,0,0,40,40,owner,0,app,0);
    child=CreateWindowExW(0,W("Edit"),0,0x40000000,0,0,24,16,owned,(handle)7,app,0);
    if (!owner || !owned || !child || !identity(owner) || !identity(owned) || !identity(child)) return 2;
    if (!EnumThreadWindows(tid,visit,0x1020304050607080ull) || seen!=3) return 3;
    ready=CreateEventW(0,0,0,0);
    resume=CreateEventW(0,0,0,0);
    u32 worker_id=0;
    handle worker=CreateThread(0,0,observer,0,0,&worker_id);
    if (!worker || !worker_id || worker_id==tid || !ready || !resume || WaitForSingleObject(ready,5000)) return 4;
    if (!DestroyWindow(owned) || !stale(child) || !stale(owned) || !SetEvent(resume)) return 5;
    u32 status=999;
    if (WaitForSingleObject(worker,5000) || !GetExitCodeThread(worker,&status) || status) return 6;
    if (!CloseHandle(worker) || !CloseHandle(resume) || !CloseHandle(ready) ||
        !DestroyWindow(owner) || !stale(owner)) return 7;
    seen=0;
    if (!EnumThreadWindows(tid,visit,0x1020304050607080ull) || seen) return 8;
    return PRINT("GUI window ownership OK\n") ? 0 : 9;
}
