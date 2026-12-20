#include "api.h"

IMPORT u32 GetModuleFileNameW(handle, u16*, u32);
IMPORT u16 *GetCommandLineW(void);

static int same(const u16 *a, const u16 *b) {
    while (*a && *a == *b) { ++a; ++b; }
    return *a == *b;
}

static int match(handle module, const u16 *path) {
    u16 name[260];
    return GetModuleFileNameW(module,name,260) && same(path,name);
}

u32 entry(void) {
    handle app=GetModuleHandleW(0);
    if (!app || !match(0,W("C:\\Program Files\\資料\\nested.exe")) ||
        !match(app,W("C:\\Program Files\\資料\\nested.exe"))) return 1;
    if (!same(GetCommandLineW(),W("\"C:\\Program Files\\資料\\nested.exe\" /S"))) return 2;
    typedef int (*Query)(handle,u32,u16*,u32*);
    Query query=(Query)GetProcAddress(GetModuleHandleW(W("kernel32")),"QueryFullProcessImageNameW");
    u16 path[260];
    u32 count=260;
    if (!query || !query(GetCurrentProcess(),0,path,&count) || !match(app,path)) return 3;
    handle local=LoadLibraryW(W("late64.dll"));
    if (!local || !match(local,W("C:\\Program Files\\資料\\late64.dll"))) return 4;
    handle another=LoadLibraryW(W("C:\\other\\remote.dll"));
    if (!another || !match(another,W("C:\\other\\remote.dll"))) return 5;
    if (!FreeLibrary(local) || !FreeLibrary(another)) return 6;
    if (!match(GetModuleHandleW(W("kernel32")),W("C:\\Windows\\System32\\kernel32.dll"))) return 7;
    // The short copy includes a terminating NUL. The error indicates truncation.
    path[4]=path[5]=0x1234;
    if (GetModuleFileNameW(0,path,5)!=5 || GetLastError()!=122 || path[4] || path[5]!=0x1234) return 8;
    return PRINT("nested image and DLL paths OK\n") ? 0 : 9;
}
