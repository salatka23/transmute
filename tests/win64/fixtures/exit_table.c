#include "api.h"

u32 entry(void) {
    typedef int (*Setup)(u32*);
    for (unsigned i=0;i<2;++i) {
        handle dll=LoadLibraryW(W("dll_exit.dll"));
        if (!dll) return 1;
        Setup setup=(Setup)GetProcAddress(dll,"setup");
        u32 state;
        if (!setup || setup(&state) || state) return 2;
        if (!FreeLibrary(dll) || state!=2121) return 3;
    }
    return PRINT("DLL-owned exit table OK\n") ? 0 : 4;
}
