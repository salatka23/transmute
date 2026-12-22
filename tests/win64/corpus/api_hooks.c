// Programs redirect system functions the way hook libraries do: they find
// memory near the function, copy its first instructions there, and write a
// jump over them. The function has to be readable, writable on request and
// still callable through the copy.
#include "compat.h"
#pragma clang diagnostic ignored "-Wdeprecated-non-prototype"

typedef unsigned long long Va;
typedef unsigned char Byte;
typedef Va (*Function)();
#define K(name) ((Function)GetProcAddress(kernel,#name))
typedef struct { Va base, allocation; DWORD first, partition; Va size; DWORD state, protection, type, padding; } Info;
static HMODULE kernel;
static Function original;
static int seen;

static Va replacement(Va number) {
    ++seen;
    return original(number+1)+1000;
}
static Va step(Va value) { return value; }

// The closest free memory below, as MinHook looks for it.
static Byte* near_memory(Va target) {
    Va at = (target & ~0xffffull)-0x10000;
    while (target-at < 0x40000000) {
        Info info;
        if (!K(VirtualQuery)(at,&info,(Va)sizeof info)) return 0;
        if (info.state == 0x10000) return (Byte*)K(VirtualAlloc)(at,(Va)4096,(Va)0x3000,(Va)0x40);
        at = (info.allocation & ~0xffffull)-0x10000;
    }
    return 0;
}
static void put4(Byte* to, long long value) {
    int i;
    for (i = 0; i < 4; ++i) to[i] = (Byte)(value >> 8*i);
}
static void put8(Byte* to, Va value) {
    int i;
    for (i = 0; i < 8; ++i) to[i] = (Byte)(value >> 8*i);
}

int main(void) {
    Info info;
    Byte* target, *memory;
    DWORD old = 0, ignored;
    int i;
    kernel = GetModuleHandleA("kernel32.dll");
    target = (Byte*)GetProcAddress(kernel,"SetHandleCount"); // returns its argument
    if (!target) return 1;
    K(VirtualQuery)((Va)target,&info,(Va)sizeof info);
    printf("code: state %lx, protection %02lx, type %lx\n",info.state,info.protection,info.type);
    printf("starts with %02x %02x %02x %02x %02x\n",target[0],target[1],target[2],target[3],target[4]);
    printf("before: %llu\n",((Function)target)(7ull));
    memory = near_memory((Va)target);
    if (!memory) return 2;
    // The copy of the first instruction, and a jump to the rest.
    for (i = 0; i < 5; ++i) memory[i] = target[i];
    memory[5] = 0xff; memory[6] = 0x25; put4(memory+7,0); put8(memory+11,(Va)target+5);
    original = (Function)memory;
    // The relay to the replacement, which is too far for a short jump.
    memory[32] = 0xff; memory[33] = 0x25; put4(memory+34,0); put8(memory+38,(Va)replacement);
    printf("writable %d,",(int)K(VirtualProtect)((Va)target,5ull,0x40ull,&old));
    printf(" was %02lx\n",old);
    target[0] = 0xe9;
    put4(target+1,(long long)(memory+32-(target+5)));
    K(VirtualProtect)((Va)target,5ull,(Va)old,&ignored);
    K(FlushInstructionCache)((Va)-1,(Va)target,5ull);
    unsigned long long got = ((Function)target)(7ull); printf("hooked: %llu, calls %d\n",got,seen);
    got = ((Function)GetProcAddress(kernel,"SetHandleCount"))(20ull); printf("by name: %llu, calls %d\n",got,seen);
    printf("others: %d\n",GetProcAddress(kernel,"SetHandleCount") == (void*)target && K(GetCurrentProcessId)() == K(GetProcessId)((Va)-1));
    K(VirtualProtect)((Va)target,5ull,0x40ull,&old);
    for (i = 0; i < 5; ++i) target[i] = memory[i];
    got = ((Function)target)(7ull); printf("restored: %llu, calls %d\n",got,seen);
    return (int)step(0);
}
