#include "compat.h"
#include "callback_api.h"

API DWORD WaitForSingleObjectEx(HANDLE,DWORD,BOOL);
API DWORD WaitForMultipleObjectsEx(DWORD,const HANDLE*,BOOL,DWORD,BOOL);

static volatile DWORD trace, owner, child_id;
static HANDLE entered;

static void CALLBACK record(ULONG_PTR value) {
    owner = GetCurrentThreadId();
    trace = trace * 10 + (DWORD)value;
    if (value == 1) QueueUserAPC(record, GetCurrentThread(), 3);
}
static DWORD WINAPI child(void* arg) {
    (void)arg;
    // The APC queued before ResumeThread must run before this entry point.
    if (trace != 123456 || owner != child_id) return 41;
    SetEvent(entered);
    if (SleepEx(3000, TRUE) != 192 || trace != 1234567 || owner != child_id) return 42;
    return 99;
}

int main(void) {
    HANDLE self = GetCurrentThread();
    DWORD main_id = GetCurrentThreadId();
    if (!QueueUserAPC(record,self,1) || !QueueUserAPC(record,self,2)) return 21;
    if (SleepEx(0,FALSE) || trace) return 22;
    if (SleepEx(0,TRUE) != 192 || trace != 123 || owner != main_id) return 23;
    if (SleepEx(0,TRUE)) return 24;
    HANDLE event = CreateEventW(NULL,FALSE,FALSE,NULL);
    if (!QueueUserAPC(record,self,4) || WaitForSingleObjectEx(event,100,TRUE) != 192 || trace != 1234) return 25;
    if (!QueueUserAPC(record,self,5) ||
        WaitForMultipleObjectsEx(1,&event,FALSE,100,TRUE) != 192 || trace != 12345) return 26;
    if (!SetEvent(event) || WaitForSingleObjectEx(event,0,TRUE) || WaitForSingleObject(event,0) != 258) return 27;
    CloseHandle(event);
    entered = CreateEventW(NULL,FALSE,FALSE,NULL);
    DWORD id;
    HANDLE thread = CreateThread(NULL,0,child,NULL,CREATE_SUSPENDED,&id);
    if (!thread || id == main_id) return 28;
    child_id = id;
    if (!QueueUserAPC(record,thread,6) || ResumeThread(thread) != 1) return 29;
    if (WaitForSingleObject(entered,3000)) return 30;
    if (!QueueUserAPC(record,thread,7) || WaitForSingleObject(thread,3000)) return 31;
    DWORD result;
    if (!GetExitCodeThread(thread,&result) || result != 99 || trace != 1234567) return 32;
    if (QueueUserAPC(record,thread,8) || GetLastError() != 31) return 33;
    CloseHandle(thread);
    CloseHandle(entered);
    printf("APC FIFO=%lu child=%lu\n", trace, result);
    return 0;
}
