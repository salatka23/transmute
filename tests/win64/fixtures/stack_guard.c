#include "api.h"

typedef struct {
    u64 address, allocation;
    u32 initial, partition;
    u64 length;
    u32 state, protect, type, pad;
} Region;
IMPORT int SetThreadStackGuarantee(u32*);
IMPORT void GetCurrentThreadStackLimits(u64*,u64*);
IMPORT int IsThreadAFiber(void);
IMPORT u64 VirtualQuery(const void*,Region*,u64);
IMPORT int _resetstkoflw(void);
typedef struct { const u32* record; void* context; } Information;

static u64 stack_limit(void) {
    u64 value;
    __asm__ volatile ("movq %%gs:16,%0" : "=r"(value));
    return value;
}
static NOINLINE int overflow_filter(Information* p) {
    return p->record[0]==0xc00000fd;
}
static NOINLINE int is_guard(u64 limit) {
    Region info;
    return VirtualQuery((void*)(limit-1),&info,sizeof(info))==sizeof(info) &&
        info.address+4096==limit && info.length==4096 && info.protect==(PAGE_READWRITE|PAGE_GUARD);
}

static volatile u32 visited;
static NOINLINE unsigned recurse(unsigned depth) {
    unsigned char frame[2592];
    frame[0]=(u8)depth;
    __asm__ volatile ("" : : "r"(frame) : "memory");
    visited=depth;
    if (depth>=3000) return 1;
    return frame[0]+recurse(depth+1);
}

static NOINLINE int repeat_overflow(void) {
    __try { recurse(1); return 0; }
    __except (overflow_filter((Information*)__exception_info())) {
        if (visited<500 || visited>=3000) return 0;
        return _resetstkoflw();
    }
}

static u32 other(void* arg) {
    u32 bytes=0;
    if (!SetThreadStackGuarantee(&bytes) || bytes || IsThreadAFiber()) return 10;
    bytes=16384;
    if (!SetThreadStackGuarantee(&bytes) || bytes) return 11;
    const u64 low=stack_limit();
    if (!is_guard(low)) return 12;
    __try { *(volatile u8*)(low-1)=7; return 13; }
    __except (overflow_filter((Information*)__exception_info())) {
        if (!_resetstkoflw()) return 14;
    }
    return is_guard(low) ? 0 : 15;
}

unsigned entry(void) {
    u64 low=0, high=0;
    GetCurrentThreadStackLimits(&low,&high);
    if (!low || low>=stack_limit() || stack_limit()>=(u64)&low || (u64)&high>=high) return 21;
    u32 bytes=0;
    if (!SetThreadStackGuarantee(&bytes) || bytes || IsThreadAFiber()) return 22;
    bytes=32769;
    if (!SetThreadStackGuarantee(&bytes) || bytes) return 23;
    const u64 limit=stack_limit();
    // Windows stack protection is page-granular even on 16 KiB hosts.
    if (limit-low<36864 || !is_guard(limit)) return 24;
    bytes=8192;
    if (!SetThreadStackGuarantee(&bytes) || bytes!=36864 || stack_limit()!=limit) return 25;
    bytes=0xffffffff;
    if (SetThreadStackGuarantee(&bytes) || stack_limit()!=limit || !is_guard(limit)) return 26;
    handle thread=CreateThread(0,0,other,0,0,0);
    if (!thread || WaitForSingleObject(thread,5000)) return 27;
    u32 code;
    if (!GetExitCodeThread(thread,&code) || !CloseHandle(thread)) return 28;
    if (code) return code;
    bytes=0;
    if (!SetThreadStackGuarantee(&bytes) || bytes!=36864) return 29;
    for (unsigned i=0;i<2;++i) {
        visited=0;
        if (!repeat_overflow() || !is_guard(limit) || stack_limit()!=limit) return 30+i;
    }
    return PRINT("Recoverable guest stack overflows OK\n") ? 0 : 32;
}
