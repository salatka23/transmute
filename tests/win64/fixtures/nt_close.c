// An NT close consumes the same object as its Win32 counterpart, while
// reporting NTSTATUS without overwriting the caller's Win32 last error.
#include "api.h"
IMPORT int CreatePipe(handle*,handle*,void*,u32);
IMPORT int SetHandleInformation(handle,u32,u32);
typedef u32 (*Close)(handle);
typedef u32 (*CreateKey)(handle,const u16*,u32,u16*,u32,u32,void*,handle*,u32*);
typedef u32 (*CloseKey)(handle);
typedef handle (*Port)(handle,handle,u64,u32);
typedef int (*Token)(handle,u32,handle*);
#define CHECK(t) do { if (!(t)) return __LINE__; } while (0)
#define INVALID 0xc0000008u
#define PROTECTED 0xc0000235u
#define MARKER 0x13572468u

static int protected_pair(handle h,Close nt,Close zw) {
    if (!SetHandleInformation(h,2,2)) return 0;
    SetLastError(MARKER);
    if (zw(h)!=PROTECTED || GetLastError()!=MARKER) return 0;
    if (CloseHandle(h) || GetLastError()!=6) return 0;
    if (!SetHandleInformation(h,2,0)) return 0;
    SetLastError(MARKER);
    if (nt(h)!=0 || zw(h)!=INVALID || GetLastError()!=MARKER) return 0;
    return !CloseHandle(h) && GetLastError()==6;
}

u32 entry(void) {
    handle native=GetModuleHandleW(W("ntdll")), kernel=GetModuleHandleW(W("kernel32"));
    Close nt=(Close)GetProcAddress(native,"NtClose");
    Close zw=(Close)GetProcAddress(native,"ZwClose");
    CHECK(nt && zw && !GetProcAddress(kernel,"NtClose") && !GetProcAddress(kernel,"ZwClose"));
    SetLastError(MARKER);
    CHECK(nt(0)==INVALID && zw((void*)0x785412342345ull)==INVALID);
    CHECK(nt(GetCurrentProcess())==INVALID && zw(GetCurrentThread())==INVALID);
    CHECK(GetLastError()==MARKER);
    CHECK(!CloseHandle((void*)0x785412342345ull) && GetLastError()==6);
    CHECK(protected_pair(CreateEventW(0,0,0,0),nt,zw));
    handle file=CreateFileW(W("nt-close"),0xc0000000,7,0,2,0,0);
    CHECK(file!=(handle)-1 && protected_pair(file,nt,zw));
    CHECK(DeleteFileW(W("nt-close")));
    handle r,w;
    CHECK(CreatePipe(&r,&w,0,0) && protected_pair(r,zw,nt) && !nt(w));
    Port create=(Port)GetProcAddress(kernel,"CreateIoCompletionPort");
    CHECK(create!=0);
    handle port=create((handle)-1,0,0,0);
    CHECK(port && !zw(port) && nt(port)==INVALID);
    handle adv=LoadLibraryW(W("advapi32"));
    CreateKey create_key=(CreateKey)GetProcAddress(adv,"RegCreateKeyExW");
    CloseKey close_key=(CloseKey)GetProcAddress(adv,"RegCloseKey");
    Token token=(Token)GetProcAddress(adv,"OpenProcessToken");
    handle key,opened;
    CHECK(create_key && close_key && token && token(GetCurrentProcess(),8,&opened));
    CHECK(!nt(opened) && !CloseHandle(opened) && GetLastError()==6);
    CHECK(!create_key((handle)(long long)(int)0x80000001,W("Software\\CloseCheck"),0,0,0,0x20019,0,&key,0));
    SetLastError(MARKER);
    CHECK(!nt(key) && zw(key)==INVALID && GetLastError()==MARKER);
    CHECK(close_key(key)==6);
    CHECK(FreeLibrary(adv));
    CHECK(PRINT("NT handles and Win32 status isolation OK\n"));
    return 0;
}
