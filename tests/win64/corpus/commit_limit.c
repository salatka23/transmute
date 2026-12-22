// Windows promises storage for each committed page, so a program that asks for
// more than memory and page file gets an error instead of an endless supply of
// zeros. The test runs with TRANSMUTE_COMMIT_LIMIT=256 (MiB).
#include "compat.h"
#pragma clang diagnostic ignored "-Wdeprecated-non-prototype"

typedef unsigned long long Va;
typedef Va (*Function)();
#define K(name) ((Function)GetProcAddress(kernel,#name))
#define C(name) ((Function)GetProcAddress(crt,#name))
#define MB(n) ((Va)(n) << 20)
enum { COMMIT = 0x1000, RESERVE = 0x2000, DECOMMIT = 0x4000, RELEASE = 0x8000, READWRITE = 4 };
static HMODULE kernel, crt;

static Va allocate(Va at, Va size, Va type) {
    SetLastError(0);
    return K(VirtualAlloc)(at,size,type,(Va)READWRITE);
}

int main(void) {
    kernel = GetModuleHandleA("kernel32.dll");
    crt = GetModuleHandleA("msvcrt.dll");
    Va status[8] = {64};
    Va limit = K(GlobalMemoryStatusEx)(status) ? status[3] >> 20 : 0;
    printf("limit %llu, available is less: %d\n",limit,status[4] <= status[3]);
    // The count that Krita's runtime read from memory it never set.
    printf("malloc of 279 GB: %d\n",C(malloc)((Va)0x40f3a2b2b8) != 0);
    printf("heap block: %d\n",K(HeapAlloc)(K(GetProcessHeap)(),(Va)0,MB(300)) != 0);
    int got = allocate(0,MB(300),COMMIT | RESERVE) != 0;
    printf("commit: %d, error %lu\n",got,GetLastError());
    // Addresses alone cost nothing.
    Va base = allocate(0,MB(4096),RESERVE);
    printf("reserve: %d\n",base != 0);
    got = allocate(base,MB(300),COMMIT) != 0;
    printf("commit in it: %d, error %lu\n",got,GetLastError());
    printf("150 MB: %d\n",allocate(base,MB(150),COMMIT) == base);
    printf("the same pages again: %d\n",allocate(base,MB(150),COMMIT) == base);
    got = allocate(base+MB(1000),MB(150),COMMIT) != 0;
    printf("150 MB more: %d, error %lu\n",got,GetLastError());
    printf("decommit: %llu\n",K(VirtualFree)(base,MB(150),(Va)DECOMMIT));
    printf("then: %d\n",allocate(base+MB(1000),MB(150),COMMIT) != 0);
    printf("release: %llu\n",K(VirtualFree)(base,(Va)0,(Va)RELEASE));
    // Freed blocks count again too.
    int blocks = 0;
    for (; blocks < 20; ++blocks) {
        Va block = C(malloc)(MB(150));
        if (!block) break;
        C(free)(block);
    }
    printf("blocks one after the other: %d\n",blocks);
    return 0;
}
