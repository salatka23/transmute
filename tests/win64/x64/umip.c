// Owned CPL3 probe. The synthetic CPU advertises UMIP. Guest CR4.UMIP
// stays enabled across the whole process, independent of host state.
#include "api.h"

typedef struct {
    u32 code, flags;
    u64 nested, address;
    u32 count;
} Record;
typedef struct { const Record* exception; u8* context; } Pointers;
static volatile unsigned hits;
static u64 bytes[] = {0x1122334455667788,0x99aabbccddeeff00};

static int inspect(void* raw) {
    Pointers* p = raw;
    const Record* e = p->exception;
    u64 rip, rbx;
    u32 flags;
    __builtin_memcpy(&rip,p->context+0xf8,8);
    __builtin_memcpy(&rbx,p->context+0x90,8);
    __builtin_memcpy(&flags,p->context+0x44,4);
    if (hits >= 12 || e->code != 0xc0000096 || e->count || e->address != rip ||
        rbx != 0x80000000u || (flags & 0x8d5) != 0x894) return 0;
    rip += hits == 11 ? 2 : 3;
    __builtin_memcpy(p->context+0xf8,&rip,8);
    ++hits;
    return -1;
}

#define PROBE(op) __asm__ volatile("movl $0x7fffffff,%%ebx; addl $1,%%ebx; " op \
                                   : : "c"(bytes) : "rax","rbx","rdx","memory","cc")

// UMIP leaves the unprivileged descriptor queries available. Derive
// selectors from the active guest instead of assuming their values here.
static int query(u16 selector, int code) {
    u32 access, limit;
    u8 lar, lsl, readable, writable;
    __asm__ volatile(
        "larl %%ecx,%%eax; setz %2; lsll %%ecx,%%edx; setz %3;"
        "verr %%cx; setz %4; verw %%cx; setz %5"
        : "=a"(access), "=d"(limit), "=m"(lar), "=m"(lsl), "=m"(readable), "=m"(writable)
        : "c"((u32)selector) : "cc");
    if (!selector) return !(lar || lsl || readable || writable);
    return lar && lsl && readable && writable == !code && limit == 0xffffffffu &&
           (access & 0x00f0ff00u) == (code ? 0x00a0fb00u : 0x00c0f300u);
}

unsigned entry(void) {
    unsigned eax, ebx, ecx, edx;
    __asm__ volatile("cpuid" : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx) : "a"(7u), "c"(0u));
    if (!(ecx & 4)) return 1;
    u16 cs, fs, gs;
    __asm__ volatile("movw %%cs,%0; movw %%fs,%1; movw %%gs,%2" : "=r"(cs), "=r"(fs), "=r"(gs));
    if (!query(cs,1) || !query(fs,0) || !query(gs,0) || !query(0,0)) return 6;
    void* token = AddVectoredExceptionHandler(1,inspect);
    if (!token) return 2;
    PROBE("sgdt (%%rcx)");
    PROBE("sidt (%%rcx)");
    PROBE("sldt (%%rcx)");
    PROBE("str (%%rcx)");
    PROBE("smsw (%%rcx)");
    PROBE("lgdt (%%rcx)");
    PROBE("lidt (%%rcx)");
    PROBE("lldt (%%rcx)");
    PROBE("ltr (%%rcx)");
    PROBE("lmsw (%%rcx)");
    PROBE("invlpg (%%rcx)");
    PROBE("rdpmc");
    if (!RemoveVectoredExceptionHandler(token) || hits != 12) return 3;
    if (bytes[0] != 0x1122334455667788 || bytes[1] != 0x99aabbccddeeff00) return 4;
    return PRINT("UMIP and descriptor privilege checks OK\n") ? 0 : 5;
}
