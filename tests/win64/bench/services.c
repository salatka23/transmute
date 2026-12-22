// Nanoseconds per call of the services programs call most, on one thread and
// with every thread allocating at once.
#include "../corpus/compat.h"

static HMODULE kernel, crt;
#define FN(module,name,result,...) result (*name)(__VA_ARGS__) = (result (*)(__VA_ARGS__))GetProcAddress(module,#name)
static BOOL (*counter)(long long*);
static long long frequency;
static void* (*allocate)(size_t);
static void (*release)(void*);

static long long now(void) { long long t; counter(&t); return t; }
static void report(const char* name, long long start, unsigned calls) {
    const long long ns = (now()-start)*1000000000/frequency;
    printf("%-18s %6lld ns\n",name,ns/calls);
}
#define TIME(name,calls_per_round,rounds,...) do { \
    const long long start = now(); \
    for (unsigned i = 0; i < (rounds); ++i) { __VA_ARGS__; } \
    report(name,start,(rounds)*(calls_per_round)); } while (0)

enum { live = 64 };
static DWORD churn(void* rounds) {
    void* blocks[live] = {0};
    unsigned seed = 12345;
    for (unsigned i = 0; i < (unsigned)(uintptr_t)rounds; ++i) {
        seed = seed*1664525+1013904223;
        const unsigned slot = (seed >> 20)%live;
        release(blocks[slot]);
        blocks[slot] = allocate(16+(seed >> 8)%500);
        *(unsigned*)blocks[slot] = seed;
    }
    for (unsigned i = 0; i < live; ++i) release(blocks[i]);
    return 0;
}

int main(void) {
    kernel = GetModuleHandleA("kernel32.dll");
    crt = LoadLibraryA("ucrtbase.dll");
    HMODULE vc = LoadLibraryA("vcruntime140.dll");
    counter = (BOOL (*)(long long*))GetProcAddress(kernel,"QueryPerformanceCounter");
    FN(kernel,QueryPerformanceFrequency,BOOL,long long*);
    FN(kernel,InitializeCriticalSection,void,void*);
    FN(kernel,EnterCriticalSection,void,void*);
    FN(kernel,LeaveCriticalSection,void,void*);
    FN(kernel,AcquireSRWLockExclusive,void,void**);
    FN(kernel,ReleaseSRWLockExclusive,void,void**);
    FN(kernel,TlsAlloc,DWORD,void);
    FN(kernel,TlsGetValue,void*,DWORD);
    FN(kernel,GetLastError,DWORD,void);
    FN(kernel,GetProcessHeap,HANDLE,void);
    FN(kernel,HeapAlloc,void*,HANDLE,DWORD,size_t);
    FN(kernel,HeapFree,BOOL,HANDLE,DWORD,void*);
    void* (*copy)(void*,const void*,size_t) = (void* (*)(void*,const void*,size_t))GetProcAddress(vc,"memcpy");
    size_t (*length)(const char*) = (size_t (*)(const char*))GetProcAddress(crt,"strlen");
    int (*compare)(const char*,const char*) = (int (*)(const char*,const char*))GetProcAddress(crt,"strcmp");
    double (*power)(double,double) = (double (*)(double,double))GetProcAddress(crt,"pow");
    allocate = (void* (*)(size_t))GetProcAddress(crt,"malloc");
    release = (void (*)(void*))GetProcAddress(crt,"free");
    QueryPerformanceFrequency(&frequency);

    enum { n = 100000 };
    static _Alignas(16) BYTE section[64];
    static void* lock;
    static char text[256] = "a string of ordinary length", other[256];
    volatile double x = 1.5;
    InitializeCriticalSection(section);
    const DWORD slot = TlsAlloc();
    const HANDLE heap = GetProcessHeap();
    TIME("GetLastError",1,n,GetLastError());
    TIME("critical section",2,n,EnterCriticalSection(section);LeaveCriticalSection(section));
    TIME("SRW lock",2,n,AcquireSRWLockExclusive(&lock);ReleaseSRWLockExclusive(&lock));
    TIME("TlsGetValue",1,n,TlsGetValue(slot));
    TIME("HeapAlloc/HeapFree",2,n,HeapFree(heap,0,HeapAlloc(heap,0,64)));
    TIME("malloc/free",2,n,release(allocate(64)));
    {
        const long long start = now();
        churn((void*)(uintptr_t)n);
        report("malloc/free mixed",start,2*n);
    }
    TIME("memcpy 32",1,n,copy(other,text,32));
    TIME("strlen",1,n,length(text));
    TIME("strcmp",1,n,compare(text,other));
    TIME("pow",1,n,x = power(x,1.0));
    // Services without a direct way: the cost of finding the implementation.
    FN(kernel,GetTickCount64,unsigned long long,void);
    FN(kernel,SetEvent,BOOL,HANDLE);
    FN(kernel,SetFilePointer,DWORD,HANDLE,LONG,LONG*,DWORD);
    BOOL (*peek)(void*,void*,DWORD,DWORD,DWORD) =
        (BOOL (*)(void*,void*,DWORD,DWORD,DWORD))GetProcAddress(LoadLibraryA("user32.dll"),"PeekMessageW");
    FN(kernel,CreateEventA,HANDLE,void*,BOOL,BOOL,const char*);
    const HANDLE event = CreateEventA(NULL,FALSE,FALSE,NULL);
    const HANDLE file = CreateFileA("bench.tmp",GENERIC_READ|GENERIC_WRITE,0,NULL,CREATE_ALWAYS,0x04000000/*DELETE_ON_CLOSE*/,NULL);
    long long message[8];
    TIME("GetTickCount64",1,n,GetTickCount64());
    TIME("event set and wait",2,n,SetEvent(event);WaitForSingleObject(event,INFINITE));
    TIME("SetFilePointer",1,n,SetFilePointer(file,0,NULL,0));
    TIME("PeekMessage",1,n,peek(message,NULL,0,0,1));

    for (unsigned threads = 1; threads <= 8; threads *= 2) {
        HANDLE workers[8];
        const long long start = now();
        for (unsigned i = 0; i < threads; ++i) workers[i] = CreateThread(NULL,0,churn,(void*)(uintptr_t)n,0,NULL);
        for (unsigned i = 0; i < threads; ++i) { WaitForSingleObject(workers[i],INFINITE); CloseHandle(workers[i]); }
        const long long ns = (now()-start)*1000000000/frequency;
        printf("%u allocating     %6lld ns per call and thread\n",threads,ns/(2*n));
    }
    return 0;
}
