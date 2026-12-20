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
IMPORT handle GetCurrentProcess(void);
IMPORT handle GetCurrentThread(void);
IMPORT u32 GetCurrentThreadId(void);
IMPORT void* VirtualAlloc(void*, u64, u32, u32);
IMPORT int VirtualFree(void*, u64, u32);
IMPORT int VirtualProtect(void*, u64, u32, u32*);
IMPORT int FlushInstructionCache(handle, const void*, u64);
IMPORT handle CreateThread(void*,u64,u32 (*)(void*),void*,u32,u32*);
IMPORT handle CreateEventW(void*,int,int,const u16*);
IMPORT int SetEvent(handle);
IMPORT u32 WaitForSingleObject(handle,u32);
IMPORT int GetExitCodeThread(handle,u32*);
IMPORT int CloseHandle(handle);
IMPORT u32 TlsAlloc(void);
IMPORT int TlsSetValue(u32,void*);
IMPORT void* TlsGetValue(u32);
IMPORT int TlsFree(u32);
IMPORT u32 FlsAlloc(void (*)(void*));
IMPORT int FlsSetValue(u32,void*);
IMPORT void* FlsGetValue(u32);
IMPORT int FlsFree(u32);
IMPORT handle CreateFileW(const u16*, u32, u32, void*, u32, u32, handle);
IMPORT int ReadFile(handle, void*, u32, u32*, void*);
IMPORT int SetFilePointerEx(handle, long long, long long*, u32);
IMPORT int GetFileSizeEx(handle,long long*);
IMPORT int DeleteFileW(const u16*);
IMPORT int CreateDirectoryW(const u16*,void*);
IMPORT void RaiseException(u32,u32,u32,const u64*);
IMPORT void* AddVectoredExceptionHandler(u32,int (*)(void*));
IMPORT u32 RemoveVectoredExceptionHandler(void*);
#define MEM_RESERVE 0x2000
#define MEM_COMMIT 0x1000
#define MEM_RELEASE 0x8000
#define MEM_DECOMMIT 0x4000
#define PAGE_READWRITE 4
#define PAGE_READONLY 2
#define PAGE_EXECUTE_READ 0x20
#define PAGE_EXECUTE_READWRITE 0x40
#define PAGE_GUARD 0x100
