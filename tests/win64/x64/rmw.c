// An x64 vectored handler inspects EXCEPTION_RECORD and CONTEXT, repairs
// protection on access violations, then retries the original instruction.
#include "api.h"

typedef struct {
    u32 code, flags;
    u64 nested, address;
    u32 count, reserved;
    u64 info[2];
} Record;
typedef struct { const Record* exception; const u8* context; } Pointers;
static u32* cell;
static volatile u32 hits, bad;
static const u32 protections[] = {1,0x104,2,1,0x104,1,0x104,2};

static int inspect(void* raw) {
    Pointers* p = raw;
    const Record* e = p->exception;
    u32 i = hits++, previous;
    if (i >= 8) return 0;
    u64 rip, rbx;
    u32 flags;
    __builtin_memcpy(&rip,p->context+0xf8,8);
    __builtin_memcpy(&rbx,p->context+0x90,8);
    __builtin_memcpy(&flags,p->context+0x44,4);
    const int guard = protections[i] & 0x100;
    const int update = i != 4 && i != 5;
    if (e->code != (guard ? 0x80000001u : 0xc0000005u) || e->count != 2 ||
        e->address != rip || e->info[0] != (u64)update || e->info[1] != (u64)cell ||
        rbx != 0x80000000u || (flags & 0x8d5) != 0x894) bad |= 1u << i;
    // PAGE_GUARD is consumed by the first access. Leave that protection
    // untouched here, so an erroneous second delivery cannot pass.
    if (!guard && !VirtualProtect(cell,4096,4,&previous)) return 0;
    return -1;
}

#define PREFIX "movl $0x7fffffff,%%ebx; addl $1,%%ebx; "
#define CLOBBERS "rbx", "memory", "cc"

unsigned entry(void) {
    cell = VirtualAlloc(0,4096,0x3000,4);
    void* token = AddVectoredExceptionHandler(1,inspect);
    if (!cell || !token) return 1;
    *cell = 10;
    static const u32 expected[] = {12,15,15,47,47,47,48,96};
    for (unsigned i = 0; i < 8; ++i) {
        u32 previous, value;
        if (!VirtualProtect(cell,4096,protections[i],&previous) || previous != 4) return 2;
        switch (i) {
        case 0:
            __asm__ volatile(PREFIX "addl $2,(%0)" : : "r"(cell) : CLOBBERS);
            break;
        case 1:
            value = 3;
            __asm__ volatile(PREFIX "xaddl %0,(%1)" : "+r"(value) : "r"(cell) : CLOBBERS);
            if (value != 12) return 3;
            break;
        case 2:
            // Even a comparison miss writes the observed value back.
            value = 100;
            __asm__ volatile(PREFIX "lock cmpxchgl %2,(%1)" : "+a"(value) : "r"(cell), "r"(99) : CLOBBERS);
            if (value != 15) return 4;
            break;
        case 3:
            __asm__ volatile(PREFIX "btsl $5,(%0)" : : "r"(cell) : CLOBBERS);
            break;
        case 4:
            __asm__ volatile(PREFIX "cmpl $47,(%0)" : : "r"(cell) : CLOBBERS);
            break;
        case 5:
            __asm__ volatile(PREFIX "btl $5,(%0)" : : "r"(cell) : CLOBBERS);
            break;
        case 6:
            __asm__ volatile(PREFIX "lock addl $1,(%0)" : : "r"(cell) : CLOBBERS);
            break;
        default:
            __asm__ volatile(PREFIX "shll $1,(%0)" : : "r"(cell) : CLOBBERS);
        }
        if (*cell != expected[i] || hits != i+1) return 5;
    }
    if (!RemoveVectoredExceptionHandler(token) || !VirtualFree(cell,0,0x8000)) return 6;
    if (bad) return 256+bad;
    return PRINT("RMW access records and guard retry OK\n") ? 0 : 7;
}
