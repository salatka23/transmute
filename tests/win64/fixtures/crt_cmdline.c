#include "api.h"

IMPORT extern char *_acmdln;
IMPORT extern u16 *_wcmdln;
IMPORT const u16* GetCommandLineW(void);

u32 entry(void) {
    const char expected[]="C:\\crt_cmdline.exe";
    const u16* wide=GetCommandLineW();
    if (!_acmdln || !_wcmdln) return 1;
    for (unsigned i=0;i<sizeof(expected);++i)
        if (_acmdln[i]!=expected[i] || _wcmdln[i]!=expected[i] || wide[i]!=expected[i]) return 2;
    handle crt=GetModuleHandleW(W("msvcrt"));
    if ((void*)&_acmdln!=GetProcAddress(crt,"_acmdln") ||
        (void*)&_wcmdln!=GetProcAddress(crt,"_wcmdln")) return 3;
    char *saved=_acmdln;
    _acmdln=saved+3;
    if (**(char**)GetProcAddress(crt,"_acmdln")!='c') return 4;
    _acmdln=saved;
    return PRINT("CRT command line data exports OK\n") ? 0 : 5;
}
