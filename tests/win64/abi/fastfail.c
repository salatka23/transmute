// Owned x64 fast-fail probe. User handlers and FLS teardown must be
// bypassed when INT 29h terminates the process, including from a worker.
#include "api.h"

static u32 mode;

static NOINLINE u32 fail(void* reason) {
    __asm__ volatile("int $0x29" : : "c"(reason) : "memory");
    return 17;
}

static void cleanup(void* p) {
    (void)p;
    PRINT("unexpected FLS teardown\n");
}

static int handler(void* pointers) {
    u32** info = pointers;
    if (mode == 2 && **info == 0xc0000096) return fail((void*)11);
    PRINT("unexpected vectored handler\n");
    return 0;
}

unsigned entry(u32 arg) {
    mode = arg;
    if (!AddVectoredExceptionHandler(1,handler)) return 1;
    u32 index = FlsAlloc(cleanup);
    if (index == (u32)-1 || !FlsSetValue(index,(void*)1)) return 2;
    if (arg == 0) return fail((void*)7);
    if (arg == 2) {
        __asm__ volatile("hlt");
        return 3;
    }
    if (arg == 4) {
        // The failure path cannot rely on usable guest stack memory.
        __asm__ volatile("movq $1, %%rsp; int $0x29" : : "c"(0xd5) : "memory");
        __builtin_unreachable();
    }
    handle thread = CreateThread(0,0,fail,(void*)5,0,0);
    if (!thread) return 4;
    if (arg == 3) for (;;) __asm__ volatile("pause");
    WaitForSingleObject(thread,5000);
    return 5;
}
