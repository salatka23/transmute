// Fibers: conversion, ping-pong switching with preserved nonvolatile state
// and floating point, per-fiber stacks, deletion and a returning fiber.
#include "api.h"
int _fltused = 1;

IMPORT void* CreateFiber(u64,void (*)(void*),void*);
IMPORT void* CreateFiberEx(u64,u64,u32,void (*)(void*),void*);
IMPORT void* ConvertThreadToFiber(void*);
IMPORT int ConvertFiberToThread(void);
IMPORT void SwitchToFiber(void*);
IMPORT void DeleteFiber(void*);
IMPORT int IsThreadAFiber(void);
IMPORT handle CreateThread(void*,u64,u32 (*)(void*),void*,u32,u32*);
IMPORT u32 WaitForSingleObject(handle,u32);
IMPORT int GetExitCodeThread(handle,u32*);
IMPORT int CloseHandle(handle);

static void* primary;
static void* worker;
static volatile u64 trace;
static volatile double accumulator;

unsigned long long __readgsqword(unsigned long);
static void* current_fiber(void) { return (void*)__readgsqword(0x20); }
static void* fiber_data(void) { return *(void**)current_fiber(); }

NOINLINE static u64 recurse(u64 n) { return n ? n + recurse(n - 1) : 0; }

static void work(void* parameter) {
    if (parameter != (void*)0x1234 || fiber_data() != (void*)0x1234 || current_fiber() != worker) ExitProcess(20);
    volatile u64 local = 7;
    for (int round = 0; round < 3; ++round) {
        trace = trace * 10 + 1;
        accumulator += 0.5;
        // A deep call on the fiber's own stack.
        if (recurse(2000) != 2001000) ExitProcess(21);
        SwitchToFiber(primary);
        if (local != 7 + round) ExitProcess(22);
        ++local;
    }
    trace = trace * 10 + 9;
    SwitchToFiber(primary);
    ExitProcess(23); // never resumed
}

static void returning(void* p) { (void)p; }

static u32 thread_main(void* p) {
    (void)p;
    // A fiber function that returns ends its thread.
    void* self = ConvertThreadToFiber(0);
    void* f = CreateFiber(0, returning, 0);
    if (!self || !f) return 1;
    SwitchToFiber(f);
    return 2; // not reached
}

int entry(void) {
    if (IsThreadAFiber()) ExitProcess(1);
    primary = ConvertThreadToFiber((void*)0x55);
    if (!primary || current_fiber() != primary || fiber_data() != (void*)0x55 || !IsThreadAFiber()) ExitProcess(2);
    if (ConvertThreadToFiber(0) || GetLastError() != 1280) ExitProcess(3);
    worker = CreateFiberEx(0x10000, 0x40000, 1, work, (void*)0x1234);
    if (!worker) ExitProcess(4);
    volatile u64 kept = 0xfeedface;
    double local = 1.25;
    for (int round = 0; round < 4; ++round) {
        trace = trace * 10 + 2;
        SwitchToFiber(worker);
        if (current_fiber() != primary || kept != 0xfeedface || local != 1.25) ExitProcess(5);
    }
    if (trace != 21212129ull) ExitProcess(6);
    if (accumulator != 1.5) ExitProcess(7);
    DeleteFiber(worker);
    if (!ConvertFiberToThread() || IsThreadAFiber()) ExitProcess(8);
    if (ConvertFiberToThread() || GetLastError() != 1281) ExitProcess(9);
    handle thread = CreateThread(0, 0, thread_main, 0, 0, 0);
    u32 code = 99;
    if (!thread || WaitForSingleObject(thread, 30000) || !GetExitCodeThread(thread, &code) || code == 1 || code == 2)
        ExitProcess(10);
    CloseHandle(thread);
    PRINT("fibers switch, preserve state and exit OK\n");
    return 0;
}
