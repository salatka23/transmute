#pragma once
// Minimal declarations for the owned, freestanding PE fixtures.
typedef unsigned u32;
typedef unsigned long long u64;
typedef unsigned short u16;
typedef unsigned char u8;
typedef void *handle;
#define IMPORT __declspec(dllimport)
#define EXPORT __declspec(dllexport)
#define NOINLINE __declspec(noinline)
#define W(s) ((const u16*)L##s)
IMPORT handle GetStdHandle(u32);
IMPORT int WriteFile(handle, const void*, u32, u32*, void*);
IMPORT __declspec(noreturn) void ExitProcess(u32);
IMPORT void SetLastError(u32);
IMPORT u32 GetLastError(void);
IMPORT handle LoadLibraryW(const u16*);
IMPORT void *GetProcAddress(handle, const char*);
IMPORT int FreeLibrary(handle);
IMPORT handle GetModuleHandleW(const u16*);
IMPORT int InitOnceExecuteOnce(void*, int (*)(void*,void*,void**), void*, void**);

static inline int print_text(const char* text, u32 length) {
    u32 done = 0;
    return WriteFile(GetStdHandle((u32)-11), text, length, &done, 0) && done == length;
}
#define PRINT(s) print_text(s, sizeof(s)-1)
