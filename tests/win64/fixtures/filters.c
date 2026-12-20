#include "api.h"

typedef int (*Filter)(void*);
typedef Filter (*SetFilter)(Filter);
typedef int (*SetThreadMode)(u32,u32*);
typedef u32 (*Mode)(void);
typedef u32 (*SetMode)(u32);
typedef void (*DebugA)(const char*);
typedef void (*DebugW)(const u16*);

static Filter unhandled;
static SetFilter install;
static SetThreadMode thread_mode;
static Mode read_mode, process_mode;
static unsigned calls;
static int direct(void* p) {
    u64* links=p;
    u32* record=(u32*)links[0];
    if (record[0]!=0xe0550100 || !links[1]) return 0;
    ++calls;
    // The top-level handler may change process policy while on this stack.
    if (install(0)!=direct) return 0;
    ((u64*)links[1])[15]=0x1234;
    return -1;
}

static int replaced(void* p) {
    u32* record=*(u32**)p;
    if (*record==0xe0550101) {
        ++calls;
        return -1;
    }
    return 0;
}

static int change(void* p) {
    if (**(u32**)p==0xe0550101 && !install(replaced)) ++calls;
    return 0; // continue search and look up the newly installed filter
}

static u32 worker(void* arg) {
    u32 old=0xdeadbeef;
    if (process_mode()!=2 || read_mode()!=2) return 1;
    if (!thread_mode(1,&old) || old!=2 || read_mode()!=1) return 2;
    if (process_mode()!=2 || !thread_mode(0,0) || read_mode()!=0) return 3;
    return 17;
}

int entry(void) {
    handle k=GetModuleHandleW(W("kernel32"));
    unhandled=(Filter)GetProcAddress(k,"UnhandledExceptionFilter");
    install=(SetFilter)GetProcAddress(k,"SetUnhandledExceptionFilter");
    DebugA debug_a=(DebugA)GetProcAddress(k,"OutputDebugStringA");
    DebugW debug_w=(DebugW)GetProcAddress(k,"OutputDebugStringW");
    thread_mode=(SetThreadMode)GetProcAddress(k,"SetThreadErrorMode");
    read_mode=(Mode)GetProcAddress(k,"GetThreadErrorMode");
    process_mode=(Mode)GetProcAddress(k,"GetErrorMode");
    SetMode set_process=(SetMode)GetProcAddress(k,"SetErrorMode");
    if (!unhandled || !install || !debug_a || !debug_w || !thread_mode ||
        !read_mode || !process_mode || !set_process) return 1;
    if (set_process(2) || process_mode()!=2) return 2;
    u32 old;
    if (!thread_mode(0x8001,&old) || read_mode()!=0x8001) return 3;
    SetLastError(0);
    if (thread_mode(0x10,&old) || GetLastError()!=87 || read_mode()!=0x8001) return 4;
    handle t=CreateThread(0,0,worker,0,0,0);
    if (!t || WaitForSingleObject(t,5000) || !GetExitCodeThread(t,&old) || old!=17 ||
        !CloseHandle(t) || read_mode()!=0x8001 || process_mode()!=2) return 5;
    debug_a("debug output must stay out of stdout");
    debug_w(W("diagnostic Ω"));
    static u32 record[38]={0xe0550100};
    static u64 context[154];
    void* pointers[2]={record,context};
    if (unhandled(pointers)!=1 || install(direct)) return 6;
    if (unhandled(pointers)!=-1 || calls!=1 || context[15]!=0x1234 || install(0)) return 7;
    if (install(replaced) || unhandled(pointers)!=1 || install(0)!=replaced) return 8;
    handle h=AddVectoredExceptionHandler(1,change);
    if (!h) return 9;
    RaiseException(0xe0550101,0,0,0);
    if (calls!=3 || !RemoveVectoredExceptionHandler(h) || install(0)!=replaced) return 10;
    return PRINT("exception filters, thread modes and diagnostics OK\n") ? 0 : 11;
}
