#include "compat.h"
#include "exceptions.h"
typedef size_t (*Query)(const void*,void*,size_t);
typedef DWORD (*Discard)(void*,size_t);
typedef BOOL (*Flush)(HANDLE,const void*,size_t);

int main(void) {
    HMODULE k = GetModuleHandleA("kernel32.dll");
    Query query = (Query)GetProcAddress(k,"VirtualQuery");
    Flush flush = (Flush)GetProcAddress(k,"FlushInstructionCache");
    const DWORD modifier = 0x40000000, rx = 0x20;
    if (!query || !flush) return 21;
    BYTE* base = VirtualAlloc(NULL,3*4096,MEM_RESERVE,PAGE_NOACCESS);
    if (!base) return 22;
    BYTE* block = base+4096;
    if (VirtualAlloc(block,4096,MEM_COMMIT,PAGE_READWRITE) != block) return 23;
    block[0] = 0xb8; block[1] = 42; block[5] = 0xc3; // mov eax,42; ret
    if (VirtualAlloc(block,4096,MEM_COMMIT,modifier | PAGE_READWRITE) || GetLastError() != 87) return 24;
    if (VirtualAlloc(block,4096,MEM_COMMIT,modifier | rx) != block) return 25;
    uintptr_t info[6];
    if (query(block,info,sizeof info) != sizeof info || info[0] != (uintptr_t)block ||
        info[1] != (uintptr_t)base || info[3] != 4096 || (DWORD)info[4] != MEM_COMMIT ||
        (((DWORD*)info)[9] & 255) != rx || block[1] != 42) return 26;
    DWORD previous;
    if (VirtualProtect(block,4096,modifier | PAGE_READWRITE,&previous) || GetLastError() != 87) return 27;
    if (!VirtualProtect(block,4096,PAGE_READWRITE,&previous) || (previous & 255) != rx) return 28;
    if (!VirtualProtect(block,4096,modifier | rx,&previous) || previous != PAGE_READWRITE) return 29;
    // Publish using normal target policy before invoking the generated code.
    if (!VirtualProtect(block,4096,rx,&previous) || !flush(GetCurrentProcess(),block,6) ||
        ((DWORD (*)(void))block)() != 42) return 30;
    Discard discard = (Discard)GetProcAddress(k,"DiscardVirtualMemory");
    if (!discard) return 32;
    if (!discard(block,4096) || ((DWORD (*)(void))block)() != 42) return 33;
    if (VirtualAlloc(block+5,1,0x80000,PAGE_NOACCESS) != block ||
        query(block,info,sizeof info) != sizeof info || (DWORD)info[4] != MEM_COMMIT ||
        ((DWORD*)info)[9] != rx) return 34;
    if (VirtualAlloc(base,3*4096,MEM_COMMIT,PAGE_READWRITE) != base) return 35;
    base[4095] = 17;
    base[8192] = 18;
    block[0] = 19;
    if (discard(block+1,4096) != 87 || discard(block,4095) != 87 || block[0] != 19) return 36;
    if (discard(block,4096) || base[4095] != 17 || base[8192] != 18) return 37;
    // The discarded contents are unspecified. Rewrite every instruction byte.
    block[0] = 0xb8; block[1] = 91; block[2] = 0; block[3] = 0; block[4] = 0; block[5] = 0xc3;
    if (!VirtualProtect(block,4096,rx,&previous) || !flush(GetCurrentProcess(),block,6) ||
        ((DWORD (*)(void))block)() != 91) return 38;
    if (!VirtualFree(base,0,MEM_RELEASE)) return 31;
    printf("guest targets page=4096 rw=denied rx=42\n");
    return 0;
}
