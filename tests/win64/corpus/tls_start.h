#pragma once
// The compiler emits dynamic initializers into .CRT$XDU. Invoke them from
// the image TLS callback on every attach and unwind its per-thread destructor
// stack on detach, just as a freestanding PE startup routine would.
extern "C" {
#pragma section(".tls", read, write)
#pragma section(".tls$ZZZ", read, write)
__declspec(allocate(".tls")) static char tls_start;
__declspec(allocate(".tls$ZZZ")) static char tls_end;
DWORD _tls_index;
typedef void (*TlsRoutine)(void);
#pragma section(".CRT$XDA", long, read)
#pragma section(".CRT$XDZ", long, read)
__declspec(allocate(".CRT$XDA")) static TlsRoutine const first_init = nullptr;
__declspec(allocate(".CRT$XDZ")) static TlsRoutine const last_init = nullptr;
static __declspec(thread) TlsRoutine dtors[16];
static __declspec(thread) unsigned count;
int __tlregdtor(TlsRoutine f) {
    if (count == 16) return -1;
    dtors[count++] = f;
    return 0;
}
__declspec(thread) bool __tls_guard;
void __dyn_tls_init(HANDLE, DWORD reason, void*) {
    if (reason == DLL_PROCESS_ATTACH || reason == DLL_THREAD_ATTACH) {
        if (__tls_guard) return;
        __tls_guard = true;
        for (uintptr_t p = (uintptr_t)&first_init + sizeof(TlsRoutine); p < (uintptr_t)&last_init; p += sizeof(TlsRoutine)) {
            TlsRoutine f = *(TlsRoutine const*)p;
            if (f) f();
        }
    } else {
        while (count) dtors[--count]();
    }
}
void __dyn_tls_on_demand_init() { __dyn_tls_init(nullptr, DLL_THREAD_ATTACH, nullptr); }
static void (*const callbacks[])(HANDLE,DWORD,void*) = {__dyn_tls_init, nullptr};
extern const struct {
    const void* start;
    const void* end;
    DWORD* index;
    const void* callbacks;
    DWORD zero_fill, flags;
} _tls_used = {&tls_start,&tls_end,&_tls_index,callbacks,0,0x00500000};
}
