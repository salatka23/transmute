#include "api.h"

typedef void (*Tick)(void*,u32,u32);
IMPORT handle CreateWaitableTimerExW(void*,const u16*,u32,u32);
IMPORT handle CreateWaitableTimerW(void*,int,const u16*);
IMPORT handle CreateWaitableTimerA(void*,int,const char*);
IMPORT handle OpenWaitableTimerW(u32,int,const u16*);
IMPORT handle OpenWaitableTimerA(u32,int,const char*);
IMPORT int SetWaitableTimer(handle,const long long*,int,Tick,void*,int);
IMPORT int SetWaitableTimerEx(handle,const long long*,int,Tick,void*,void*,u32);
IMPORT int CancelWaitableTimer(handle);
IMPORT void GetSystemTimeAsFileTime(u64*);
IMPORT u32 SleepEx(u32,int);
IMPORT u32 WaitForMultipleObjects(u32,handle*,int,u32);

static u32 issuer;
static u64 earliest;
static volatile unsigned callbacks;
static handle timer;

static void tick(void *argument, u32 lo, u32 hi) {
    u64 now;
    GetSystemTimeAsFileTime(&now);
    u64 value=lo+((u64)hi<<32);
    if (issuer!=GetCurrentThreadId() || argument!=timer || value<earliest || value>now)
        callbacks=90;
    else ++callbacks;
    // Reentrant cancellation must not deadlock or repeat a queued APC.
    if (!CancelWaitableTimer(timer)) callbacks=91;
}

static u32 worker(void *arg) {
    issuer=GetCurrentThreadId();
    long long due=-30000;
    GetSystemTimeAsFileTime(&earliest);
    if (!SetWaitableTimer(timer,&due,20,tick,timer,0)) return 61;
    if (SleepEx(2000,1)!=192 || callbacks!=1) return 62;
    if (SleepEx(2,1) || callbacks!=1) return 63;
    return 17;
}

unsigned entry(void) {
    long long soon=-50000, now=1, far=-1000000000;
    if (CreateWaitableTimerExW(0,0,4,0x1f0003) || GetLastError()!=87) return 1;
    timer=CreateWaitableTimerExW(0,W("clock"),2,0x1f0003);
    if (!timer) return 2;
    handle alias=OpenWaitableTimerA(0x100000,0,"clock");
    if (!alias || SetWaitableTimer(alias,&soon,0,0,0,0) || GetLastError()!=5) return 3;
    if (CreateEventW(0,0,0,W("clock")) || GetLastError()!=6) return 4;
    handle other=CreateWaitableTimerA(0,1,"clock");
    if (!other || GetLastError()!=183 || !CloseHandle(other)) return 5;
    if (WaitForSingleObject(timer,0)!=258) return 6;
    if (SetWaitableTimer(timer,&soon,-1,0,0,0) || GetLastError()!=87) return 7;
    if (!SetWaitableTimerEx(timer,&soon,0,0,0,0,0)) return 8;
    handle event=CreateEventW(0,0,0,0), many[]={event,alias};
    if (!event || WaitForMultipleObjects(2,many,0,2000)!=1 || WaitForSingleObject(timer,0)!=258) return 9;
    if (!SetWaitableTimer(timer,&soon,4,0,0,0)) return 10;
    for (unsigned i=0;i<3;++i) if (WaitForSingleObject(alias,2000)) return 11;
    if (!CancelWaitableTimer(timer) || !SetWaitableTimer(timer,&far,0,0,0,0)) return 12;
    if (WaitForSingleObject(timer,3)!=258 || !CancelWaitableTimer(timer)) return 13;

    handle manual=CreateWaitableTimerW(0,1,0);
    if (!manual || !SetWaitableTimer(manual,&now,0,tick,timer,0)) return 14;
    if (WaitForSingleObject(manual,2000) || !CancelWaitableTimer(manual)) return 15;
    if (WaitForSingleObject(manual,0) || SleepEx(1,1) || callbacks) return 16;
    if (!SetWaitableTimer(manual,&far,0,0,0,0) || WaitForSingleObject(manual,0)!=258) return 17;
    if (!CloseHandle(manual) || !CloseHandle(alias) || !CloseHandle(event)) return 18;
    handle t=CreateThread(0,0,worker,0,0,0);
    u32 status;
    if (!t || WaitForSingleObject(t,4000) || !GetExitCodeThread(t,&status) || status!=17) return 19;
    if (!CloseHandle(t) || callbacks!=1 || !CloseHandle(timer)) return 20;
    if (OpenWaitableTimerW(0x100000,0,W("clock")) || GetLastError()!=2) return 21;
    return PRINT("Waitable timers, reset, cancellation and APC delivery OK\n") ? 0 : 22;
}
