#include "api.h"

// Explicit PE TLS directory for a freestanding image. Exercise both static
// TLS through GS:[58h] and Windows TLS/FLS services on a real host worker.
typedef void (*TlsCallback)(void*,u32,void*);
static volatile u32 attaches, detaches, destructors, process_attach;
static u32 index, fiber, extra[100];
static handle gate, ready;
static volatile u64 main_teb;
u32 _tls_index;
__attribute__((section(".tls"))) u32 initial[] = {100, 7};
static inline u64 gs_self(void) {
    u64 p;
    __asm__ volatile ("movq %%gs:0x30,%0" : "=r"(p));
    return p;
}
static inline u32* current(void) {
    u32** table;
    __asm__ volatile ("movq %%gs:0x58,%0" : "=r"(table));
    return table[_tls_index];
}
static void on_tls(void* image, u32 reason, void* reserved) {
    (void)image;
    (void)reserved;
    if (reason == 1 && current()[0] == 100) ++process_attach;
    if (reason == 2 && current()[1] == 7) ++attaches;
    if (reason == 3 && current()[0] == 110) ++detaches;
}
static TlsCallback callbacks[] = {on_tls, 0};
const struct {
    u32* start;
    u32* end;
    u32* index;
    TlsCallback* callbacks;
    u32 zero, flags;
} _tls_used = {initial,initial+2,&_tls_index,callbacks,8,0x00500000};
static void destructor(void* value) {
    if (value == (void*)88 || value == (void*)99) ++destructors;
}
static u32 worker(void* arg) {
    if (!gs_self() || gs_self() == main_teb || !GetCurrentThreadId()) return 80;
    if (current()[0] != 100 || current()[1] != 7 || current()[2]) return 81;
    current()[0] += (u32)(u64)arg;
    if (TlsGetValue(index) || FlsGetValue(fiber)) return 82;
    if (!TlsSetValue(index,(void*)0x1100) || !FlsSetValue(fiber,(void*)99)) return 83;
    for (unsigned i=0; i<100; ++i) if (!TlsSetValue(extra[i],(void*)(u64)(3*i+1))) return 84;
    SetLastError(0x5432);
    if (!SetEvent(ready) || WaitForSingleObject(gate,5000) != 0) return 85;
    if (GetLastError() != 0x5432 || TlsGetValue(index) != (void*)0x1100) return 86;
    for (unsigned i=0; i<100; ++i) if ((u64)TlsGetValue(extra[i]) != 3*i+1) return 87;
    return current()[0] + 456;
}
unsigned entry(void) {
    main_teb = gs_self();
    if (!main_teb || process_attach != 1 || current()[0] != 100 || current()[2]) return 1;
    current()[0] = 123;
    index = TlsAlloc();
    fiber = FlsAlloc(destructor);
    for (unsigned i=0; i<100; ++i) if ((extra[i] = TlsAlloc()) == ~0u) return 2;
    if (!TlsSetValue(index,(void*)0x77) || !FlsSetValue(fiber,(void*)88)) return 3;
    gate = CreateEventW(0,0,0,0);
    ready = CreateEventW(0,0,0,0);
    u32 id = 0, status = 0;
    SetLastError(0x1234);
    handle h = CreateThread(0,0,worker,(void*)10,0,&id);
    if (!h || id == GetCurrentThreadId() || WaitForSingleObject(ready,5000) != 0) return 4;
    if (GetLastError() != 0x1234 || TlsGetValue(index) != (void*)0x77 || FlsGetValue(fiber) != (void*)88) return 5;
    if (WaitForSingleObject(h,0) != 258 || !GetExitCodeThread(h,&status) || status != 259) return 6;
    if (!SetEvent(gate) || WaitForSingleObject(h,5000) != 0 || !GetExitCodeThread(h,&status)) return 7;
    if (status != 566) return status;
    if (attaches != 1 || detaches != 1 || destructors != 1 || current()[0] != 123) return 8;
    if (!CloseHandle(h) || !CloseHandle(gate) || !CloseHandle(ready)) return 9;
    for (unsigned i=0; i<100; ++i) if (!TlsFree(extra[i])) return 10;
    if (!TlsFree(index) || !FlsFree(fiber) || destructors != 2) return 11;
    return PRINT("worker=566 TLS=100 slots FLS=2 TEB isolated\n") ? 0 : 12;
}
