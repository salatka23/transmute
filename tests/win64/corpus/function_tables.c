#include "compat.h"
#include "exceptions.h"

typedef struct { DWORD begin, end, unwind; } Function;
_Static_assert(sizeof(Function) == 12, "AMD64 RUNTIME_FUNCTION");
typedef BYTE (*Add)(Function*,DWORD,uintptr_t);
typedef BYTE (*Remove)(Function*);
typedef DWORD (*AddGrowable)(HANDLE*,Function*,DWORD,DWORD,uintptr_t,uintptr_t);
typedef void (*Grow)(HANDLE,DWORD);
typedef void (*Delete)(HANDLE);
typedef Function* (*Lookup)(uintptr_t,uintptr_t*,void*);
typedef uintptr_t (*Unwind)(DWORD,uintptr_t,uintptr_t,Function*,void*,uintptr_t*,uintptr_t*,void*);
typedef void (*Capture)(void*);
static Lookup lookup;
static Function table[2]; // separate from the generated code allocation
static uintptr_t code;
static int visits;

static DWORD handler(EXCEPTION_RECORD* record, uintptr_t frame, BYTE* context, uintptr_t* dispatch) {
    uintptr_t base;
    if (record->ExceptionCode != 0xe0123456 || !context || dispatch[0] != code+0x110 ||
        dispatch[1] != code || dispatch[2] != (uintptr_t)table || dispatch[3] != frame ||
        dispatch[6] != code+0x200 || dispatch[7] != code+0x30c ||
        lookup(dispatch[0],&base,NULL) != table || base != code) return 1;
    ++visits;
    return 0; // ExceptionContinueExecution
}

__declspec(noinline) static DWORD raise_from_code(void) {
    RaiseException(0xe0123456,0,0,NULL);
    return 42;
}

static void literal(BYTE* p, uintptr_t target) {
    for (unsigned i = 0; i < 8; ++i) p[i] = (BYTE)(target >> (8*i));
}

static int generate(void) {
    static const BYTE body[] = {
        0x48,0x83,0xec,0x28,             // sub rsp,40
        0x48,0xb8,0,0,0,0,0,0,0,0,      // mov rax,&raise_from_code
        0xff,0xd0,0x90,                   // call rax; nop
        0x48,0x83,0xc4,0x28,0xc3          // add rsp,40; ret
    };
    static const BYTE thunk[] = {0x48,0xb8,0,0,0,0,0,0,0,0,0xff,0xe0};
    // Version 1, exception handler, 4-byte prolog, one UWOP_ALLOC_SMALL.
    static const BYTE metadata[] = {9,4,1,0,4,0x42,0,0,0,2,0,0,0,0,0,0};
    BYTE* block = VirtualAlloc(NULL,4096,MEM_RESERVE | MEM_COMMIT,PAGE_READWRITE);
    if (!block) return 0;
    for (unsigned i = 0; i < sizeof body; ++i) block[0x100+i] = body[i];
    for (unsigned i = 0; i < sizeof thunk; ++i) block[0x200+i] = thunk[i];
    for (unsigned i = 0; i < sizeof metadata; ++i) block[0x300+i] = metadata[i];
    literal(block+0x106,(uintptr_t)&raise_from_code);
    literal(block+0x202,(uintptr_t)&handler);
    code = (uintptr_t)block;
    DWORD prior;
    return VirtualProtect(block,4096,0x20,&prior);
}

int main(void) {
    HMODULE nt = GetModuleHandleA("ntdll.dll");
    Add add = (Add)GetProcAddress(nt,"RtlAddFunctionTable");
    Remove remove = (Remove)GetProcAddress(nt,"RtlDeleteFunctionTable");
    AddGrowable dynamic = (AddGrowable)GetProcAddress(nt,"RtlAddGrowableFunctionTable");
    Grow grow = (Grow)GetProcAddress(nt,"RtlGrowFunctionTable");
    Delete drop = (Delete)GetProcAddress(nt,"RtlDeleteGrowableFunctionTable");
    lookup = (Lookup)GetProcAddress(nt,"RtlLookupFunctionEntry");
    Unwind unwind = (Unwind)GetProcAddress(nt,"RtlVirtualUnwind");
    Capture capture = (Capture)GetProcAddress(nt,"RtlCaptureContext");
    if (!add || !remove || !dynamic || !grow || !drop || !lookup || !unwind || !capture) return 21;
    if (!generate()) return 22;
    table[0] = (Function){0x100,0x116,0x300};
    table[1] = (Function){0x200,0x20c,0x300};
    uintptr_t base = 0;
    if (lookup(code+0x100,&base,NULL) || remove(table)) return 23;
    // RtlAddFunctionTable only records the table, as Windows does: an
    // unaligned table, an empty one and a repeated one are all accepted, and
    // each registration takes one RtlDeleteFunctionTable.
    static BYTE raw[sizeof(Function) + 3];
    Function* odd = (Function*)(raw + 3);
    for (unsigned i = 0; i < sizeof(Function); ++i) raw[3+i] = ((const BYTE*)table)[i];
    if (!add(odd,1,code) || lookup(code+0x100,&base,NULL) != odd || base != code ||
        !remove(odd) || remove(odd) || lookup(code+0x100,&base,NULL)) return 36;
    if (!add(table,0,code) || lookup(code+0x100,&base,NULL) || !remove(table) || remove(table)) return 37;
    if (!add(table,1,code) || !add(table,1,code)) return 38;
    if (lookup(code+0x100,&base,NULL) != table || base != code ||
        lookup(code+0x115,&base,NULL) != table || lookup(code+0x116,&base,NULL)) return 24;
    static __declspec(align(16)) BYTE context[0x4d0];
    static uintptr_t stack[8];
    stack[5] = 0x12345678;
    capture(context);
    *(uintptr_t*)(context+0x98) = (uintptr_t)stack;
    uintptr_t data = 0, frame = 0;
    if (unwind(1,code,code+0x110,table,context,&data,&frame,NULL) != code+0x200 ||
        data != code+0x30c || frame != (uintptr_t)stack || *(uintptr_t*)(context+0xf8) != stack[5] ||
        *(uintptr_t*)(context+0x98) != (uintptr_t)(stack+6)) return 25;
    if (!remove(table) || lookup(code+0x100,&base,NULL) != table ||
        !remove(table) || remove(table) || lookup(code+0x100,&base,NULL)) return 26;
    HANDLE token = NULL;
    if (!dynamic(&token,table,2,1,code,code+4096) ||
        !dynamic(&token,table,1,2,code,code+0x110) ||
        !dynamic(&token,(Function*)0x1110,1,2,code,code+4096) ||
        !dynamic((HANDLE*)1,table,1,2,code,code+4096) || token ||
        lookup(code+0x100,&base,NULL)) return 27;
    if (dynamic(&token,table,0,2,code,code+4096) || !token || lookup(code+0x100,&base,NULL)) return 28;
    grow(token,1);
    if (lookup(code+0x110,&base,NULL) != table || lookup(code+0x200,&base,NULL)) return 29;
    table[1].begin = 0x110;
    grow(token,2);
    if (lookup(code+0x200,&base,NULL)) return 30;
    table[1].begin = 0x200;
    grow(token,2);
    grow(token,1); // shrinking the active part is invalid
    grow(token,3); // capacity is two entries
    if (lookup(code+0x200,&base,NULL) != table+1 || base != code) return 31;
    if (((DWORD (*)(void))(code+0x100))() != 42 || visits != 1) return 32;
    drop(token);
    grow(token,1);
    if (lookup(code+0x100,&base,NULL)) return 33;
    if (!add(table,2,code) || ((DWORD (*)(void))(code+0x100))() != 42 || visits != 2 || !remove(table)) return 34;
    if (!VirtualFree((void*)code,0,MEM_RELEASE)) return 35;
    printf("dynamic unwind entries=2 stack=48 callbacks=2 resumed=42\n");
    return 0;
}
