#include "api.h"

IMPORT const u16* GetCommandLineW(void);
IMPORT u32 GetCurrentDirectoryW(u32, u16*);
IMPORT u32 GetFileType(handle);
IMPORT int PeekNamedPipe(handle,void*,u32,u32*,u32*,u32*);

static int same(const u16* a, const u16* b) {
    for (; *a && *a == *b; ++a, ++b) {}
    return *a == *b;
}

u32 entry(void) {
    static u16 cwd[64];
    if (!same(GetCommandLineW(), W("\"C:\\工具 box\\потомок.exe\" \"тест Ω\" \"\""))) return 11;
    if (!GetCurrentDirectoryW(64, cwd) || !same(cwd, W("C:\\рабочая"))) return 12;
    handle in = GetStdHandle((u32)-10);
    if (GetFileType(in) != 3 || GetFileType(GetStdHandle((u32)-11)) != 3) return 13;
    u32 done = 0, word = 0, available = 0;
    if (!PeekNamedPipe(in, &word, 4, &done, &available, 0) || done != 4 ||
        available < 4 || word != 0x676e6970) return 18;
    if (!ReadFile(in, &word, 4, &done, 0) || done != 4 || word != 0x676e6970) return 14;
    if (!ReadFile(in, &word, 4, &done, 0) || done != 4 || word != 0x676e6f70) return 17;
    if (!PRINT("child-out\n")) return 15;
    if (!WriteFile(GetStdHandle((u32)-12), "child-err\n", 10, &done, 0) || done != 10) return 16;
    ExitProcess(0xbadc0ffeu);
}
