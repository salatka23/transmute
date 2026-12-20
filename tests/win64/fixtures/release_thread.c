#include "api.h"

typedef void (*Setup)(void*,volatile u32*,void*);
static volatile u32 events;

unsigned entry(void) {
    handle dll = LoadLibraryW(W("release_worker.dll"));
    if (!dll || LoadLibraryW(W("RELEASE_WORKER")) != dll) return 1;
    void* finish = GetProcAddress(GetModuleHandleW(W("kernel32")),"FreeLibraryAndExitThread");
    if (!finish) return 2;
    Setup setup = (Setup)GetProcAddress(dll,"configure");
    u32 (*worker)(void*) = (u32 (*)(void*))GetProcAddress(dll,"start");
    if (!setup || !worker) return 3;
    // mov eax, 0xabcdef00 / ret. Only translated on the two worker threads.
    static const u8 bytes[] = {0xb8,0x00,0xef,0xcd,0xab,0xc3};
    u8* code = VirtualAlloc(0,4096,MEM_COMMIT | MEM_RESERVE,PAGE_READWRITE);
    if (!code) return 4;
    for (unsigned i=0; i<sizeof(bytes); ++i) code[i]=bytes[i];
    u32 previous;
    if (!VirtualProtect(code,4096,PAGE_EXECUTE_READ,&previous) ||
        !FlushInstructionCache(GetCurrentProcess(),code,sizeof(bytes))) return 5;
    setup(finish,&events,code);
    for (u64 i=1;i<=2;++i) {
        handle thread = CreateThread(0,0,worker,(void*)i,0,0);
        u32 status;
        if (!thread || WaitForSingleObject(thread,5000) ||
            !GetExitCodeThread(thread,&status) || !CloseHandle(thread)) return 6;
        if (status != 0xabcdef00u+i) return 7;
        // First release leaves one reference, so DLL_THREAD_DETACH runs.
        // Final release sends DLL_PROCESS_DETACH while still in the service.
        if (events != (i == 1 ? 123 : 12320)) return 8;
        if (GetModuleHandleW(W("release_worker.dll")) != (i == 1 ? dll : 0)) return 9;
    }
    if (!VirtualFree(code,0,MEM_RELEASE)) return 10;
    return PRINT("worker released DLL, status and detach sequence OK\n") ? 0 : 11;
}
