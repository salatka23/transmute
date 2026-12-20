#include "api.h"

IMPORT int InitOnceBeginInitialize(void*,u32,int*,void**);
IMPORT int InitOnceComplete(void*,u32,void*);
IMPORT void InitOnceInitialize(void*);
enum { check = 1, asynchronous = 2, failed = 4 };
static void* once;
static void* parallel;
static handle started, done;
static u32 attempts;
static int retry(void* self, void* arg, void** context) {
    if (self != &once || arg != (void*)24) return 0;
    if (++attempts == 1) { SetLastError(456); return 0; }
    *context = (void*)0x1234567887654320ull;
    return 1;
}

static u32 wait_for_context(void* arg) {
    void* result = 0;
    int pending = -1;
    if (arg != &parallel || !SetEvent(started)) return 1;
    if (!InitOnceBeginInitialize(arg,0,&pending,&result) || pending ||
        result != (void*)0x420 || !SetEvent(done)) return 2;
    return 71;
}

int entry(void) {
    int pending = -1;
    void* result = 0;
    if (InitOnceBeginInitialize(&once,check,&pending,&result)) return 1;
    if (!InitOnceBeginInitialize(&once,0,&pending,0) || !pending) return 2;
    if (InitOnceBeginInitialize(&once,asynchronous,&pending,0) ||
        InitOnceComplete(&once,0,(void*)7) || InitOnceComplete(&once,asynchronous,0)) return 3;
    if (!InitOnceComplete(&once,failed,0) || InitOnceComplete(&once,0,0)) return 4;
    if (InitOnceExecuteOnce(&once,retry,(void*)24,&result) || GetLastError() != 456) return 5;
    if (!InitOnceExecuteOnce(&once,retry,(void*)24,&result) ||
        result != (void*)0x1234567887654320ull || attempts != 2) return 6;
    if (!InitOnceExecuteOnce(&once,retry,(void*)24,0) || attempts != 2) return 7;
    result = 0;
    if (!InitOnceBeginInitialize(&once,check,&pending,&result) || pending ||
        result != (void*)0x1234567887654320ull) return 8;
    InitOnceInitialize(&once);
    if (!InitOnceBeginInitialize(&once,asynchronous,&pending,0) || !pending ||
        !InitOnceBeginInitialize(&once,asynchronous,&pending,0) || !pending ||
        InitOnceComplete(&once,asynchronous|failed,0) || InitOnceComplete(&once,0,0)) return 9;
    if (!InitOnceComplete(&once,asynchronous,(void*)32) ||
        InitOnceComplete(&once,asynchronous,(void*)48) ||
        !InitOnceBeginInitialize(&once,check,&pending,&result) || pending || result != (void*)32) return 10;

    started = CreateEventW(0,1,0,0);
    done = CreateEventW(0,1,0,0);
    if (!started || !done || !InitOnceBeginInitialize(&parallel,0,&pending,0) || !pending) return 11;
    handle worker = CreateThread(0,0,wait_for_context,&parallel,0,0);
    if (!worker || WaitForSingleObject(started,3000) || WaitForSingleObject(done,5) != 258) return 12;
    if (!InitOnceComplete(&parallel,0,(void*)0x420) || WaitForSingleObject(done,3000) ||
        WaitForSingleObject(worker,3000)) return 13;
    u32 exit_code = 0;
    if (!GetExitCodeThread(worker,&exit_code) || exit_code != 71 ||
        !CloseHandle(worker) || !CloseHandle(done) || !CloseHandle(started)) return 14;
    return PRINT("InitOnce retry, async winner and waiting worker OK\n") ? 0 : 15;
}
