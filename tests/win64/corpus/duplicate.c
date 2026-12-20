#include "compat.h"
API HANDLE CreateEventW(void*,BOOL,BOOL,const WCHAR*);
API BOOL SetEvent(HANDLE);
API DWORD GetCurrentThreadId(void);
typedef BOOL (*Duplicate)(HANDLE,HANDLE,HANDLE,HANDLE*,DWORD,BOOL,DWORD);
typedef BOOL (*GetInfo)(HANDLE,DWORD*);
typedef BOOL (*SetInfo)(HANDLE,DWORD,DWORD);
typedef DWORD (*Id)(HANDLE);
static Duplicate duplicate;
static Id id;
static HANDLE worker_copy;

static DWORD worker(void* ignored) {
    (void)ignored;
    HANDLE p = GetCurrentProcess();
    if (!duplicate(p,GetCurrentThread(),p,&worker_copy,0,FALSE,2)) return 1;
    return id(worker_copy) == GetCurrentThreadId() ? 77 : 2;
}

int main(void) {
    HMODULE k = GetModuleHandleA("kernel32.dll");
    duplicate = (Duplicate)GetProcAddress(k,"DuplicateHandle");
    GetInfo get = (GetInfo)GetProcAddress(k,"GetHandleInformation");
    SetInfo set = (SetInfo)GetProcAddress(k,"SetHandleInformation");
    id = (Id)GetProcAddress(k,"GetThreadId");
    if (!duplicate || !get || !set || !id) return 21;
    HANDLE p = GetCurrentProcess(), current = GetCurrentThread(), copy;
    DWORD value;
    if (!duplicate(p,current,p,&copy,0,TRUE,2) || current == copy || id(copy) != GetCurrentThreadId() ||
        !get(copy,&value) || value != 1) return 22;
    if (!set(copy,3,2) || CloseHandle(copy) || GetLastError() != 6 || !set(copy,2,0) || !CloseHandle(copy)) return 23;
    HANDLE e = CreateEventW(NULL,FALSE,FALSE,NULL), wait, signal;
    if (!e || !duplicate(p,e,p,&wait,0x100000,FALSE,0) ||
        !duplicate(p,e,p,&signal,2,FALSE,1) || CloseHandle(e) || GetLastError() != 6) return 24;
    if (SetEvent(wait) || GetLastError() != 5 || WaitForSingleObject(signal,0) != INFINITE ||
        GetLastError() != 5 || !SetEvent(signal) || WaitForSingleObject(wait,0)) return 25;
    if (duplicate(p,wait,p,&copy,2,FALSE,0) || GetLastError() != 5) return 26;
    if (!duplicate(p,wait,NULL,NULL,0,FALSE,1) || CloseHandle(wait) || GetLastError() != 6) return 27;
    if (duplicate(p,signal,p,(HANDLE*)1,0,FALSE,3) || GetLastError() != 998 ||
        SetEvent(signal) || GetLastError() != 6) return 28;
    DWORD tid;
    HANDLE thread = CreateThread(NULL,0,worker,NULL,0,&tid);
    if (!thread || WaitForSingleObject(thread,2000) || !CloseHandle(thread) ||
        !worker_copy || id(worker_copy) != tid || WaitForSingleObject(worker_copy,0) ||
        !GetExitCodeThread(worker_copy,&value) || value != 77 || !CloseHandle(worker_copy)) return 29;
    printf("duplicates thread=77 event=shared protect=1 restricted=1\n");
    return 0;
}
