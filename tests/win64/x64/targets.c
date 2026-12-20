// A branch to a noncanonical target faults before stack changes. A
// canonical inaccessible target instead faults at the instruction fetch.
#include "api.h"

typedef struct {
    u32 code, flags;
    u64 nested, address;
    u32 count, reserved;
    u64 info[2];
} Record;
typedef struct { const Record* exception; u8* context; } Pointers;
static volatile u64 branch, resume, sp;
static volatile u32 hits, bad;
static u64 target;
static unsigned action, general_protection;
enum { Call, Jump, Return, Return16, Read, Write, Misaligned };

static int inspect(void* raw) {
    Pointers* p = raw;
    const Record* e = p->exception;
    u64 rip, rsp, rbx;
    u32 flags;
    __builtin_memcpy(&rip,p->context+0xf8,8);
    __builtin_memcpy(&rsp,p->context+0x98,8);
    __builtin_memcpy(&rbx,p->context+0x90,8);
    __builtin_memcpy(&flags,p->context+0x44,4);
    if (++hits > 27) return 0;
    const int fetch = !general_protection && action < Read;
    const u64 access = fetch ? 8 : !general_protection && action == Write ? 1 : 0;
    u64 expected_sp = sp;
    if (general_protection && (action == Return || action == Return16)) expected_sp -= 8;
    if (fetch && action == Call) expected_sp -= 8;
    if (fetch && action == Return16) expected_sp += 16;
    // Windows reports #GP as a read at -1. #PF identifies the access
    // type and actual linear address.
    if (e->code != 0xc0000005u || e->flags || e->count != 2 || e->address != rip ||
        rip != (fetch ? target : branch) || e->info[0] != access ||
        e->info[1] != (general_protection ? ~(u64)0 : target) || rsp != expected_sp ||
        rbx != 0x80000000u || (flags & 0x8d5) != 0x894) bad = hits;
    if (fetch && action == Call && rsp == expected_sp && *(const u64*)rsp != resume) bad = hits;
    const u64 next = resume, stack = sp;
    __builtin_memcpy(p->context+0xf8,&next,8);
    __builtin_memcpy(p->context+0x98,&stack,8);
    return -1;
}

#define TRY(prepare, instruction) \
    __asm__ volatile("leaq 1f(%%rip),%%r8; movq %%r8,%0; " \
                     "leaq 2f(%%rip),%%r8; movq %%r8,%1; movq %%rsp,%2; " \
                     "movl $0x7fffffff,%%ebx; addl $1,%%ebx; " prepare \
                     "1: " instruction "; 2:" \
                     : "=m"(branch),"=m"(resume),"=m"(sp) : "c"(target) \
                     : "r8", "rbx", "xmm0", "memory", "cc")

unsigned entry(void) {
    void* page = VirtualAlloc(0,4096,0x3000,4);
    void* token = AddVectoredExceptionHandler(1,inspect);
    if (!page || !token) return 1;
    const u64 addresses[] = {0x0000800000000000ull,0xffff800000000000ull,(u64)page,
                             0x7fffffffffff,0x7fffabcd1000};
    for (unsigned i = 0; i < 5; ++i) {
        target = addresses[i];
        general_protection = i == 0;
        action = Call;
        TRY("", "callq *%%rcx");
        action = Jump;
        TRY("", "jmpq *%%rcx");
        action = Return;
        TRY("pushq %%rcx; ", "retq");
        action = Return16;
        TRY("pushq %%rcx; ", "retq $16");
    }
    general_protection = 1;
    target = addresses[0];
    action = Read;
    TRY("", "movq (%%rcx), %%r8");
    action = Write;
    TRY("", "movq %%r8, (%%rcx)");
    TRY("", "lock addq $1, (%%rcx)");
    // The first NOP is legal, the second is over 15 bytes.
    TRY("", ".rept 14; .byte 0x66; .endr; .byte 0x90");
    TRY("", ".rept 15; .byte 0x66; .endr; .byte 0x90");
    target = (u64)page + 1;
    action = Misaligned;
    TRY("", "movaps (%%rcx), %%xmm0");
    u32 previous;
    if (!VirtualProtect(page,4096,1,&previous)) return 2;
    general_protection = 0;
    action = Read;
    TRY("", "movq (%%rcx), %%r8");
    action = Write;
    TRY("", "movq %%r8, (%%rcx)");
    if (!RemoveVectoredExceptionHandler(token) || !VirtualFree(page,0,0x8000)) return 3;
    if (hits != 27 || bad) return 16+bad;
    return PRINT("Branch targets and access records OK\n") ? 0 : 4;
}
