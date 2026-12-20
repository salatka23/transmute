// Freestanding DLL startup for PE TLS and the linker-ordered .CRT$XCU array.
#pragma section(".tls", read, write)
#pragma section(".tls$ZZZ", read, write)
__declspec(allocate(".tls")) static char tls_start;
__declspec(allocate(".tls$ZZZ")) static char tls_end;
DWORD _tls_index;
static void (*const callbacks[])(HANDLE,DWORD,void*) = {NULL};
const struct {
    const void* start;
    const void* end;
    DWORD* index;
    const void* callbacks;
    DWORD zero_fill, flags;
} _tls_used = {&tls_start,&tls_end,&_tls_index,callbacks,0,0x00500000};
typedef void (*Ctor)(void);
#pragma section(".CRT$XCA", long, read)
#pragma section(".CRT$XCZ", long, read)
__declspec(allocate(".CRT$XCA")) static Ctor const first_ctor = 0;
__declspec(allocate(".CRT$XCZ")) static Ctor const last_ctor = 0;
BOOL WINAPI DllMain(HINSTANCE,DWORD,LPVOID);
BOOL dll_start(HINSTANCE instance, DWORD reason, LPVOID reserved) {
    if (reason == DLL_PROCESS_ATTACH) {
        for (uintptr_t p = (uintptr_t)&first_ctor + sizeof(Ctor); p < (uintptr_t)&last_ctor; p += sizeof(Ctor)) {
            Ctor entry = *(Ctor const*)p;
            if (entry) entry();
        }
    }
    return DllMain(instance, reason, reserved);
}
