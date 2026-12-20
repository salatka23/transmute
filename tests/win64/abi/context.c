// Owned AMD64 CONTEXT test. A vectored handler edits the logical x87
// stack and XMM3, then resumes interrupted guest code after UD2.
#include "api.h"

IMPORT void RtlCaptureContext(void*);
typedef struct { const u32* exception; u8* context; } Pointers;
static u8 capture[0x4d0] __attribute__((aligned(16)));
static volatile unsigned hits;
static const u64 initial[] = {7,11,13,17};

static u16 word(const u8* at) {
    u16 v;
    __builtin_memcpy(&v,at,2);
    return v;
}
static u64 quad(const u8* at) {
    u64 v;
    __builtin_memcpy(&v,at,8);
    return v;
}
static void put_quad(u8* at, u64 value) { __builtin_memcpy(at,&value,8); }
static void put_word(u8* at, u16 value) { __builtin_memcpy(at,&value,2); }

static int captured(const u8* c) {
    return (c[0x30] & 8) && word(c+0x100) == 0x037f && (word(c+0x102) & 0x3800) == 0x3000 &&
           c[0x104] == 0xc0 && quad(c+0x120) == 0 && word(c+0x128) == 0 &&
           quad(c+0x130) == 0x8000000000000000ULL && word(c+0x138) == 0x3fff;
}

static int resume(void* pointers) {
    Pointers* p = pointers;
    if (*p->exception != 0xc000001d) return 0;
    u8* c = p->context;
    if (captured(c) && quad(c+0x1d0) == 7) ++hits;
    put_quad(c+0xf8,quad(c+0xf8)+2);
    put_word(c+0x100,0x0f7f); // truncate toward zero
    put_quad(c+0x120,0xb000000000000000ULL);
    put_word(c+0x128,0x4000); // ST(0) = 2.75
    put_quad(c+0x1d0,19);
    // Callback-local state must not leak into the resumed context.
    __asm__ volatile("fninit; vpxor %%ymm3, %%ymm3, %%ymm3" : : : "st","ymm3");
    return -1;
}

unsigned entry(void) {
    void* token = AddVectoredExceptionHandler(1,resume);
    if (!token) return 1;
    __asm__ volatile("fninit; fld1; fldz" : : : "st","st(1)");
    RtlCaptureContext(capture);
    u64 result[4];
    u16 mode, status;
    int first, second;
    __asm__ volatile("vmovdqu %5, %%ymm3; ud2; vmovdqu %%ymm3, %0;"
                     "fnstcw %1; fistpl %2; fistpl %3; fnstsw %4; fninit"
                     : "=m"(result),"=m"(mode),"=m"(first),"=m"(second),"=m"(status)
                     : "m"(initial) : "ymm3","st","st(1)","memory");
    if (!RemoveVectoredExceptionHandler(token)) return 2;
    if (!captured(capture)) return 3;
    if (hits != 1 || mode != 0x0f7f || first != 2 || second != 1 || (status & 0x3800)) return 4;
    if (result[0] != 19 || result[1] != 11 || result[2] != 13 || result[3] != 17) return 5;
    return PRINT("x87 context and YMM preservation OK\n") ? 0 : 6;
}
