#include "api.h"

// Windows BOOL is 32 bits. These deliberately wide argument slots stand
// in for a compiler reusing caller stack space that still holds a pointer.
static int (*duplicate)(handle,handle,handle,handle*,u32,u64,u32);
static int (*info)(handle,u32*);
static handle (*pipe_server)(const u16*,u32,u32,u32,u32,u32,u32,void*);
#define CHECK(x) do { if (!(x)) return __LINE__; } while (0)

static int verify(handle token) {
    handle p=GetCurrentProcess(), copy=0;
    for (u32 bit=0;bit<=1;++bit) {
        u32 flags=99;
        if (!duplicate(p,token,p,&copy,0,0x6ab41c3100000000ull|bit,2) ||
            !info(copy,&flags) || flags!=bit || !CloseHandle(copy)) return 0;
    }
    return 1;
}

u32 entry(void) {
    handle k=GetModuleHandleW(W("kernel32.dll"));
    duplicate=(__typeof__(duplicate))GetProcAddress(k,"DuplicateHandle");
    info=(__typeof__(info))GetProcAddress(k,"GetHandleInformation");
    pipe_server=(__typeof__(pipe_server))GetProcAddress(k,"CreateNamedPipeW");
    CHECK(duplicate && info && pipe_server);
    handle server=pipe_server(W("\\\\.\\pipe\\bool-width"),3,0,1,512,512,0,0);
    CHECK(server!=(handle)-1);
    int process=verify(GetCurrentProcess());
    int thread=verify(GetCurrentThread());
    int pipe=verify(server);
    CHECK(CloseHandle(server));
    if (!process || !thread || !pipe) return (!process) | ((!thread)<<1) | ((!pipe)<<2);
    CHECK(PRINT("Win64 BOOL stack argument width OK\n"));
    return 0;
}
