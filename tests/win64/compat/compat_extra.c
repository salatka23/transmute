// SearchPath, same-process memory access, volumes, activation contexts,
// thread locales, FoldString and heap queries as documented on Microsoft Learn.
#include "api.h"

IMPORT u32 SearchPathW(const u16*,const u16*,const u16*,u32,u16*,u16**);
IMPORT int SetSearchPathMode(u32);
IMPORT int ReadProcessMemory(handle,const void*,void*,u64,u64*);
IMPORT int WriteProcessMemory(handle,void*,const void*,u64,u64*);
IMPORT int VirtualLock(void*,u64);
IMPORT int GetSystemTimeAdjustment(u32*,u32*,int*);
IMPORT int SetSystemTime(const void*);
IMPORT u32 GetThreadLocale(void);
IMPORT int SetThreadLocale(u32);
IMPORT u64 HeapCompact(handle,u32);
IMPORT int HeapQueryInformation(handle,int,void*,u64,u64*);
IMPORT int FoldStringW(u32,const u16*,int,u16*,int);
IMPORT handle FindFirstVolumeW(u16*,u32);
IMPORT int FindNextVolumeW(handle,u16*,u32);
IMPORT int FindVolumeClose(handle);
IMPORT int GetVolumeNameForVolumeMountPointW(const u16*,u16*,u32);
IMPORT int GetVolumePathNamesForVolumeNameW(const u16*,u16*,u32,u32*);
IMPORT int EnumResourceNamesW(handle,const u16*,int (*)(handle,const u16*,u16*,u64),u64);
IMPORT handle CreateActCtxW(const void*);
IMPORT int ActivateActCtx(handle,u64*);
IMPORT int DeactivateActCtx(u32,u64);
IMPORT int GetCurrentActCtx(handle*);
IMPORT void ReleaseActCtx(handle);
IMPORT handle GetProcessHeap(void);
IMPORT handle CreateFileW(const u16*,u32,u32,void*,u32,u32,handle);
IMPORT int CloseHandle(handle);
IMPORT int CreateDirectoryW(const u16*,void*);

static int same(const u16* a, const u16* b) {
    for (; *a && *a == *b; ++a, ++b) {}
    return *a == *b;
}

static int names(handle module, const u16* type, u16* name, u64 param) {
    (void)module; (void)type; (void)name; ++*(int*)param;
    return 1;
}

static int search(void) {
    CreateDirectoryW(W("C:\\tools"), 0);
    handle file = CreateFileW(W("C:\\tools\\helper.exe"), 0x40000000, 0, 0, 2, 0x80, 0);
    if (file == (handle)-1) return 1;
    CloseHandle(file);
    u16 buffer[260];
    u16* part = 0;
    u32 n = SearchPathW(W("C:\\tools"), W("helper"), W(".exe"), 260, buffer, &part);
    if (n != 19 || !same(buffer, W("C:\\tools\\helper.exe")) || !part || !same(part, W("helper.exe"))) return 2;
    if (SearchPathW(W("C:\\tools"), W("helper.exe"), 0, 5, buffer, 0) != 20) return 3;
    if (SearchPathW(W("C:\\tools"), W("missing.exe"), 0, 260, buffer, 0) || GetLastError() != 2) return 4;
    if (!SearchPathW(0, W("C:\\tools\\helper.exe"), 0, 260, buffer, 0)) return 5;
    if (!SetSearchPathMode(1) || SetSearchPathMode(0x10001) || GetLastError() != 87) return 6;
    return 0;
}

static int memory(void) {
    u64 source = 0x1122334455667788ull, target = 0, done = 0;
    if (!ReadProcessMemory(GetCurrentProcess(), &source, &target, 8, &done) || target != source || done != 8) return 10;
    u64 value = 7;
    if (!WriteProcessMemory(GetCurrentProcess(), &target, &value, 8, 0) || target != 7) return 11;
    if (ReadProcessMemory(GetCurrentProcess(), (void*)0x10, &target, 8, &done) || GetLastError() != 299 || done) return 12;
    if (!VirtualLock(&source, 8)) return 13;
    u32 adjustment = 0, increment = 0;
    int disabled = 0;
    if (!GetSystemTimeAdjustment(&adjustment, &increment, &disabled) || !increment || !disabled) return 14;
    u16 time[8] = {2026, 1, 0, 1, 0, 0, 0, 0};
    if (SetSystemTime(time) || GetLastError() != 1314) return 15;
    if (!SetThreadLocale(0x007f) || GetThreadLocale() != 0x007f) return 16;
    if (SetThreadLocale(0x7fff) || GetLastError() != 87) return 17;
    if (!HeapCompact(GetProcessHeap(), 0)) return 18;
    u32 info = 0;
    u64 length = 0;
    if (!HeapQueryInformation(GetProcessHeap(), 0, &info, 4, &length) || info != 2 || length != 4) return 19;
    return 0;
}

static int strings(void) {
    u16 out[16];
    // Arabic-Indic and fullwidth digits fold to ASCII; fullwidth letters
    // fold with MAP_FOLDCZONE.
    const u16 input[] = {0x0661, 0xff12, 0xff21, 0};
    if (FoldStringW(0x80, input, -1, out, 16) != 4 || out[0] != '1' || out[1] != '2' || out[2] != 0xff21) return 20;
    if (FoldStringW(0x90, input, -1, out, 16) != 4 || out[2] != 'A') return 21;
    const u16 composed[] = {0x00e9, 0};
    if (FoldStringW(0x40, composed, -1, out, 16) != 3 || out[0] != 'e' || out[1] != 0x0301) return 22;
    if (FoldStringW(0x20, out, -1, out + 8, 8) != 2 || out[8] != 0x00e9) return 23;
    if (FoldStringW(0x60, composed, -1, out, 16) || GetLastError() != 1004) return 24;
    if (FoldStringW(0x40, composed, -1, out, 1) || GetLastError() != 122) return 25;
    return 0;
}

static int volumes(void) {
    u16 name[64], again[64], paths[16];
    handle find = FindFirstVolumeW(name, 64);
    if (find == (handle)-1 || name[0] != '\\' || name[48] != '\\') return 30;
    if (FindNextVolumeW(find, again, 64) || GetLastError() != 18 || !FindVolumeClose(find)) return 31;
    if (!GetVolumeNameForVolumeMountPointW(W("C:\\"), again, 64) || !same(again, name)) return 32;
    u32 needed = 0;
    if (!GetVolumePathNamesForVolumeNameW(name, paths, 16, &needed) || !same(paths, W("C:\\")) ||
        paths[4] || needed != 5) return 33;
    return 0;
}

static int contexts(void) {
    int count = 0;
    if (EnumResourceNamesW(0, (const u16*)24, names, (u64)&count) || GetLastError() != 1812) return 40;
    handle file = CreateFileW(W("C:\\app.manifest"), 0x40000000, 0, 0, 2, 0x80, 0);
    if (file == (handle)-1) return 41;
    CloseHandle(file);
    struct { u32 size, flags; const u16* source; u16 arch, lang; u32 pad; const u16* dir; const u16* res; const u16* app; handle module; } actctx = {
        sizeof actctx, 0, W("C:\\app.manifest"), 0, 0, 0, 0, 0, 0, 0 };
    handle context = CreateActCtxW(&actctx);
    if (context == (handle)-1) return 42;
    u64 cookie = 0;
    handle current = 0;
    if (!ActivateActCtx(context, &cookie) || !GetCurrentActCtx(&current) || current != context) return 43;
    ReleaseActCtx(current);
    if (!DeactivateActCtx(0, cookie) || !GetCurrentActCtx(&current) || current) return 44;
    ReleaseActCtx(context);
    actctx.source = W("C:\\missing.manifest");
    if (CreateActCtxW(&actctx) != (handle)-1 && GetLastError() != 2) return 45;
    return 0;
}

int entry(void) {
    int code = search();
    if (!code) code = memory();
    if (!code) code = strings();
    if (!code) code = volumes();
    if (!code) code = contexts();
    if (code) ExitProcess(code);
    PRINT("search paths, volumes, contexts and process memory OK\n");
    return 0;
}
