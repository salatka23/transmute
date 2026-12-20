#include "api.h"

typedef u32 (*Current)(void);
typedef void (*CurrentEx)(void*);
static Current current;
static CurrentEx current_ex;
static volatile u32 reported_thread;

static u64 sample(u32* id) {
    u32 lo,hi,aux;
    __asm__ volatile ("rdtscp":"=a"(lo),"=d"(hi),"=c"(aux)::"memory");
    *id=aux;
    return (u64)hi<<32|lo;
}

static u32 check(void* arg) {
    reported_thread=GetCurrentThreadId();
    u32 expected=(u32)(u64)arg;
    u32 number=0xffffffff,aux,aux2;
    u64 earlier=sample(&aux);
    u64 id;
    __asm__ volatile ("rdpid %0":"=r"(id));
    current_ex(&number);
    if (number!=(expected<<16) || current()!=expected) return 1;
    if (id!=expected || aux!=expected) return 2;
    if (sample(&aux2)<earlier || aux2!=expected) return 3;
    return 0;
}

int entry(void) {
    handle k=GetModuleHandleW(W("kernel32.dll"));
    current=(Current)GetProcAddress(k,"GetCurrentProcessorNumber");
    current_ex=(CurrentEx)GetProcAddress(k,"GetCurrentProcessorNumberEx");
    if (!current || !current_ex) return 10;
    if (check(0)) return 11;
    for (u32 i=1;i<=9;i++) {
        u32 code,id;
        handle worker=CreateThread(0,0,check,(void*)(u64)(i%8),0,&id);
        if (!worker || WaitForSingleObject(worker,5000)) return 12;
        if (!id || id==GetCurrentThreadId() || id!=reported_thread ||
             !GetExitCodeThread(worker,&code) || !CloseHandle(worker)) return 13;
        if (code) return 20+code;
    }
    if (check(0)) return 14;
    return PRINT("Eight virtual processors agree across x64, Win32 and thread creation\n") ? 0 : 99;
}
