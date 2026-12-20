#include "api.h"

typedef unsigned (*Fn)(unsigned, unsigned, unsigned, unsigned, unsigned, unsigned);
IMPORT unsigned combine(unsigned, unsigned, unsigned, unsigned, unsigned, unsigned);
static void* outer;
static void* inner;
static unsigned invoked;

static int second(void* once, void* parameter, void** context) {
    if (once != &inner || parameter != (void*)12) return 0;
    SetLastError(0xabcd);
    if (GetLastError() != 0xabcd) return 0;
    ++invoked;
    *context = (void*)24;
    return 1;
}

static int first(void* once, void* parameter, void** context) {
    void* out = 0;
    if (once != &outer || parameter != (void*)8) return 0;
    if (!InitOnceExecuteOnce(&inner,second,(void*)12,&out) || out != (void*)24) return 0;
    if (combine(1,2,3,4,5,6) != 108) return 0;
    ++invoked;
    *context = (void*)32;
    return 1;
}

unsigned entry(void) {
    if (combine(1,2,3,4,5,6) != 108) return 11;
    handle dll = LoadLibraryW(W("Math64.DLL"));
    if (!dll || dll != GetModuleHandleW(W("math64.dll"))) return 12;
    Fn by_name = (Fn)GetProcAddress(dll,"combine");
    Fn by_ordinal = (Fn)GetProcAddress(dll,(const char*)7);
    if (!by_name || by_ordinal != by_name || by_ordinal(6,5,4,3,2,1) != 73) return 13;
    if (GetProcAddress(dll,"absent") || GetLastError() != 127) return 14;
    if (!FreeLibrary(dll) || combine(1,2,3,4,5,6) != 108) return 15;
    if (LoadLibraryW(W("no_such_module.dll")) || GetLastError() != 126) return 16;
    handle late = LoadLibraryW(W("late64.dll"));
    if (!late) return 20;
    unsigned (*observe)(unsigned*) = (unsigned (*)(unsigned*))GetProcAddress(late, "observe");
    unsigned state = 0;
    if (!observe || observe(&state) != 0x1234 || state != 0x1234) return 21;
    if (!FreeLibrary(late) || state != 0x5678 || GetModuleHandleW(W("late64.dll"))) return 22;
    void* out = 0;
    if (!InitOnceExecuteOnce(&outer,first,(void*)8,&out) || out != (void*)32) return 17;
    out = 0;
    if (!InitOnceExecuteOnce(&outer,first,(void*)16,&out) || out != (void*)32 || invoked != 2) return 18;
    if (!PRINT("DLL 108/73; callbacks 2; Win64 OK\n")) return 19;
    ExitProcess(0);
}
