// Locks, heap blocks and string primitives under the conditions where a short
// cut can go wrong: several threads at once, blocks freed by another thread,
// and data that ends where the next page is inaccessible.
#include "compat.h"

#define GET(name,result,...) result (*name)(__VA_ARGS__) = (result (*)(__VA_ARGS__))GetProcAddress(kernel,#name)
#define CHECK(condition) do { if (!(condition)) { printf("line %d failed\n",__LINE__); return 1; } } while (0)

static void (*enter)(void*), (*leave)(void*);
static void (*exclusive)(void**), (*release_exclusive)(void**), (*shared)(void**), (*release_shared)(void**);
static BOOL (*sleep_srw)(void**,void**,DWORD,DWORD);
static void (*wake_one)(void**), (*wake_all)(void**);
static BOOL (*wait_address)(volatile void*,void*,size_t,DWORD);
static void (*wake_address)(void*);
static void* (*resize_block)(void*,size_t);

enum { threads = 6, rounds = 20000, slots = 256 };
static _Alignas(16) BYTE section[64];
static void *data_lock, *queue_lock, *not_empty, *not_full;
static unsigned counted, pair[2], torn;
static unsigned queue[16], head, tail, consumed, sum;
static void* volatile exchange[slots];
static unsigned damaged;

static DWORD locks(void* argument) {
    const unsigned id = (unsigned)(uintptr_t)argument;
    for (unsigned i = 0; i < rounds; ++i) {
        enter(section);
        enter(section); // recursive
        ++counted;
        leave(section);
        leave(section);
        if ((i + id) % 4) {
            shared(&data_lock);
            const unsigned a = pair[0], b = pair[1];
            release_shared(&data_lock);
            if (a != b) __atomic_fetch_add(&torn,1,__ATOMIC_RELAXED);
        } else {
            exclusive(&data_lock);
            ++pair[0];
            ++pair[1];
            release_exclusive(&data_lock);
        }
    }
    return 0;
}

static DWORD produce(void* argument) {
    (void)argument;
    for (unsigned i = 1; i <= rounds; ++i) {
        exclusive(&queue_lock);
        while (head - tail == 16) sleep_srw(&not_full,&queue_lock,INFINITE,0);
        queue[head++ % 16] = i;
        release_exclusive(&queue_lock);
        wake_one(&not_empty);
    }
    return 0;
}
static DWORD consume(void* argument) {
    (void)argument;
    for (;;) {
        exclusive(&queue_lock);
        while (head == tail && consumed < 3 * rounds) sleep_srw(&not_empty,&queue_lock,INFINITE,0);
        if (consumed == 3 * rounds) {
            release_exclusive(&queue_lock);
            wake_all(&not_empty);
            return 0;
        }
        sum += queue[tail++ % 16];
        ++consumed;
        release_exclusive(&queue_lock);
        wake_one(&not_full);
    }
}

// Each block carries its own size and a pattern; another thread may free it.
static void* make(unsigned seed) {
    const unsigned size = 8 + seed % 1500;
    unsigned char* p = malloc(size);
    *(unsigned*)p = size;
    memset(p + 4,size & 255,size - 4);
    return p;
}
static void destroy(unsigned char* p) {
    if (!p) return;
    const unsigned size = *(unsigned*)p;
    for (unsigned i = 4; i < size; ++i)
        if (p[i] != (size & 255)) { __atomic_fetch_add(&damaged,1,__ATOMIC_RELAXED); break; }
    free(p);
}
static DWORD blocks(void* argument) {
    unsigned seed = 77 + (unsigned)(uintptr_t)argument;
    for (unsigned i = 0; i < rounds; ++i) {
        seed = seed * 1664525 + 1013904223;
        unsigned char* p = make(seed >> 8);
        if (!(seed >> 30)) { // grow in place or by moving
            const unsigned size = *(unsigned*)p, larger = size + 40 + (seed >> 12) % 600;
            p = resize_block(p,larger);
            for (unsigned k = 4; k < size; ++k)
                if (p[k] != (size & 255)) { __atomic_fetch_add(&damaged,1,__ATOMIC_RELAXED); break; }
            *(unsigned*)p = larger;
            memset(p + 4,larger & 255,larger - 4);
        }
        destroy(__atomic_exchange_n(&exchange[(seed >> 16) % slots],p,__ATOMIC_ACQ_REL));
    }
    return 0;
}

static volatile unsigned turn;
static DWORD answer(void* argument) {
    (void)argument;
    for (unsigned i = 0; i < 2000; ++i) {
        unsigned seen;
        while ((seen = turn) != 2 * i + 1) wait_address(&turn,&seen,sizeof seen,INFINITE);
        turn = 2 * i + 2;
        wake_address((void*)&turn);
    }
    return 0;
}

int main(void) {
    HMODULE kernel = GetModuleHandleA("kernel32.dll");
    GET(InitializeCriticalSection,void,void*);
    GET(VirtualAlloc,void*,void*,size_t,DWORD,DWORD);
    GET(VirtualProtect,BOOL,void*,size_t,DWORD,DWORD*);
    GET(HeapAlloc,void*,HANDLE,DWORD,size_t);
    GET(HeapReAlloc,void*,HANDLE,DWORD,void*,size_t);
    GET(HeapSize,size_t,HANDLE,DWORD,const void*);
    GET(HeapFree,BOOL,HANDLE,DWORD,void*);
    GET(HeapValidate,BOOL,HANDLE,DWORD,const void*);
    GET(GetProcessHeap,HANDLE,void);
    GET(TlsAlloc,DWORD,void);
    GET(TlsFree,BOOL,DWORD);
    GET(TlsSetValue,BOOL,DWORD,void*);
    GET(TlsGetValue,void*,DWORD);
    GET(SetLastError,void,DWORD);
    *(void**)&enter = GetProcAddress(kernel,"EnterCriticalSection");
    *(void**)&leave = GetProcAddress(kernel,"LeaveCriticalSection");
    *(void**)&exclusive = GetProcAddress(kernel,"AcquireSRWLockExclusive");
    *(void**)&release_exclusive = GetProcAddress(kernel,"ReleaseSRWLockExclusive");
    *(void**)&shared = GetProcAddress(kernel,"AcquireSRWLockShared");
    *(void**)&release_shared = GetProcAddress(kernel,"ReleaseSRWLockShared");
    *(void**)&sleep_srw = GetProcAddress(kernel,"SleepConditionVariableSRW");
    *(void**)&wake_one = GetProcAddress(kernel,"WakeConditionVariable");
    *(void**)&wake_all = GetProcAddress(kernel,"WakeAllConditionVariable");
    HMODULE base = LoadLibraryA("api-ms-win-core-synch-l1-2-0.dll");
    *(void**)&wait_address = GetProcAddress(base,"WaitOnAddress");
    *(void**)&wake_address = GetProcAddress(base,"WakeByAddressSingle");
    *(void**)&resize_block = GetProcAddress(LoadLibraryA("ucrtbase.dll"),"realloc");
    CHECK(wait_address && wake_address && resize_block && sleep_srw);

    HANDLE workers[threads];
    InitializeCriticalSection(section);
    for (unsigned i = 0; i < threads; ++i) workers[i] = CreateThread(NULL,0,locks,(void*)(uintptr_t)i,0,NULL);
    for (unsigned i = 0; i < threads; ++i) WaitForSingleObject(workers[i],INFINITE);
    CHECK(counted == threads * rounds && pair[0] == threads * rounds / 4 && pair[1] == pair[0] && !torn);

    for (unsigned i = 0; i < threads; ++i)
        workers[i] = CreateThread(NULL,0,i % 2 ? consume : produce,NULL,0,NULL);
    for (unsigned i = 0; i < threads; ++i) WaitForSingleObject(workers[i],INFINITE);
    CHECK(consumed == 3 * rounds && sum == 3u * (rounds / 2u * (rounds + 1u)));

    for (unsigned i = 0; i < threads; ++i) workers[i] = CreateThread(NULL,0,blocks,(void*)(uintptr_t)i,0,NULL);
    for (unsigned i = 0; i < threads; ++i) WaitForSingleObject(workers[i],INFINITE);
    for (unsigned i = 0; i < slots; ++i) destroy(exchange[i]);
    CHECK(!damaged);

    workers[0] = CreateThread(NULL,0,answer,NULL,0,NULL);
    for (unsigned i = 0; i < 2000; ++i) {
        turn = 2 * i + 1;
        wake_address((void*)&turn);
        unsigned seen;
        while ((seen = turn) != 2 * i + 2) wait_address(&turn,&seen,sizeof seen,INFINITE);
    }
    WaitForSingleObject(workers[0],INFINITE);
    unsigned same = turn;
    CHECK(!wait_address(&turn,&same,sizeof same,20) && GetLastError() == 1460);
    printf("threads locks=%u queue=%u\n",counted,consumed);

    const HANDLE heap = GetProcessHeap();
    for (unsigned size = 0; size <= 2100; size += 7) {
        unsigned char* p = HeapAlloc(heap,8,size); // HEAP_ZERO_MEMORY
        CHECK(p && !((uintptr_t)p & 15) && HeapSize(heap,0,p) == size && HeapValidate(heap,0,p));
        for (unsigned i = 0; i < size; ++i) CHECK(!p[i]);
        memset(p,0xcc,size);
        p = HeapReAlloc(heap,8,p,size + 100);
        CHECK(p && HeapSize(heap,0,p) == size + 100);
        for (unsigned i = 0; i < size + 100; ++i) CHECK(p[i] == (i < size ? 0xcc : 0));
        CHECK(HeapFree(heap,0,p));
    }

    // Two pages, the second one inaccessible.
    char* page = VirtualAlloc(NULL,8192,0x3000,4);
    DWORD old;
    CHECK(page && VirtualProtect(page + 4096,4096,1,&old));
    for (unsigned n = 0; n < 300; ++n) {
        char* text = page + 4095 - n;
        memset(text,'x',n);
        text[n] = 0;
        char copy[301];
        memcpy(copy,text,n + 1);
        CHECK(strlen(text) == n && !strcmp(text,copy) && !memcmp(text,copy,n + 1));
        if (n) {
            copy[n - 1] = 'y';
            CHECK(strcmp(text,copy) < 0 && strcmp(copy,text) > 0 && memcmp(copy,text,n) > 0);
            copy[n - 1] = 0;
            CHECK(strcmp(text,copy) > 0);
            copy[n - 1] = (char)0xe9; // compared as unsigned
            CHECK(strcmp(text,copy) < 0);
        }
        WCHAR* wide = (WCHAR*)(page + 4096) - (n + 1);
        for (unsigned i = 0; i < n; ++i) wide[i] = 0x8000 + i;
        wide[n] = 0;
        CHECK(wcslen(wide) == n && !wcscmp(wide,wide));
    }
    char overlap[] = "0123456789";
    void* (*move)(void*,const void*,size_t) =
        (void* (*)(void*,const void*,size_t))GetProcAddress(LoadLibraryA("vcruntime140.dll"),"memmove");
    CHECK(move(overlap + 2,overlap,8) == overlap + 2 && !strcmp(overlap,"0101234567"));

    const DWORD slot = TlsAlloc();
    CHECK(TlsSetValue(slot,overlap));
    SetLastError(5);
    CHECK(TlsGetValue(slot) == overlap && !GetLastError());
    CHECK(!TlsGetValue(5000) && GetLastError() == 87);
    CHECK(!TlsSetValue(5000,overlap) && TlsFree(slot));
    printf("single thread ok\n");
    return 0;
}
