// Exercise Windows exception dispatch after a retired guest instruction.
// The handler uses CONTEXT to request each additional step.
#include "api.h"

typedef struct {
    u32 code, flags;
    u64 nested, address;
    u32 count, reserved;
    u64 info[2];
} Record;
typedef struct { const Record* exception; u8* context; } Pointers;
static volatile u64 first, second, third;
static volatile unsigned hits, bad;
static u32* cell;
static const u8 source[] = {7, 42, 91};
static u8 copy[3];

static int inspect(void* raw) {
    Pointers* p = raw;
    const Record* e = p->exception;
    u32 flags;
    u64 live, rip, rbx, rcx;
    __asm__ volatile("pushfq; popq %0" : "=r"(live));
    __builtin_memcpy(&flags,p->context+0x44,4);
    __builtin_memcpy(&rcx,p->context+0x80,8);
    __builtin_memcpy(&rbx,p->context+0x90,8);
    __builtin_memcpy(&rip,p->context+0xf8,8);
    const unsigned i = ++hits;
    if (i > 9 || (live & 0x100) || e->address != rip || e->flags) return 0;
    if (i == 7) {
        u32 previous;
        if (e->code != 0xc0000005u || e->count != 2 || e->info[0] || e->info[1] != (u64)cell ||
            rip != first || !(flags & 0x100) || !VirtualProtect(cell,4096,4,&previous)) return 0;
        *cell = 1234;
        return -1; // Retry the load under TF.
    }
    if (e->code != 0x80000004u || e->count || (flags & 0x100)) return 0;
    if (i <= 3) {
        if (rip != (i == 1 ? first : i == 2 ? second : third) ||
            rbx != (i == 3 ? 0x80000002u : 0x80000000u) ||
            (i < 3 && (flags & 0x8d5) != 0x894)) bad = i;
    } else if (i <= 6) {
        if (rip != (i < 6 ? first : second) || rcx != 6-i) bad = i;
        for (unsigned j = 0; j < 3; ++j)
            if (copy[j] != (j < i-3 ? source[j] : 0)) bad = i;
    } else if (i == 8) {
        if (rip != second || rbx != 1234) bad = i;
    } else if (rip != first) bad = i;
    if (i == 1 || i == 2 || i == 4 || i == 5) {
        flags |= 0x100;
        __builtin_memcpy(p->context+0x44,&flags,4);
    }
    return -1;
}

#define ARM "pushfq; orq $0x100,(%%rsp); popfq; "
#define LABELS "leaq 1f(%%rip),%%r8; movq %%r8,%0; leaq 2f(%%rip),%%r8; movq %%r8,%1; "

unsigned entry(void) {
    void* token = AddVectoredExceptionHandler(1,inspect);
    if (!token) return 1;
    __asm__ volatile(LABELS "leaq 3f(%%rip),%%r8; movq %%r8,%2; movl $0x7fffffff,%%ebx; "
                     ARM "addl $1,%%ebx; 1: jmp 2f; ud2; 2: addl $2,%%ebx; 3:"
                     : "=m"(first),"=m"(second),"=m"(third) : : "r8","rbx","cc","memory");
    if (hits != 3 || bad) return 10+bad;
    const u8* in = source;
    u8* out = copy;
    u64 count = 3;
    __asm__ volatile(LABELS ARM "1: rep movsb; 2:"
                     : "=m"(first),"=m"(second),"+S"(in),"+D"(out),"+c"(count) : : "r8","cc","memory");
    if (hits != 6 || bad || count || in != source+3 || out != copy+3) return 20+bad;
    cell = VirtualAlloc(0,4096,0x3000,1);
    if (!cell) return 2;
    __asm__ volatile(LABELS ARM "1: movl (%%rcx),%%ebx; 2:"
                     : "=m"(first),"=m"(second) : "c"(cell) : "r8","rbx","cc","memory");
    if (hits != 8 || bad) return 30+bad;
    // The second POPFQ begins under TF and is itself stepped even
    // though its stack operand restores a flags image with TF clear.
    __asm__ volatile("leaq 1f(%%rip),%%r8; movq %%r8,%0; pushfq; " ARM "popfq; 1:"
                     : "=m"(first) : : "r8","cc","memory");
    if (hits != 9 || bad) return 40+bad;
    if (!RemoveVectoredExceptionHandler(token) || !VirtualFree(cell,0,0x8000)) return 3;
    return PRINT("Single-step retirement and retry OK\n") ? 0 : 4;
}
