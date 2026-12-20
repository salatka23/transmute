#include "compat.h"
typedef OVERLAPPED Overlap;
typedef struct { uintptr_t key; Overlap* request; uintptr_t internal; DWORD bytes; } Entry;
_Static_assert(sizeof(Overlap) == 32 && sizeof(Entry) == 32, "Win64 I/O layouts");
typedef HANDLE (*Create)(HANDLE,HANDLE,uintptr_t,DWORD);
typedef BOOL (*Post)(HANDLE,DWORD,uintptr_t,Overlap*);
typedef BOOL (*Take)(HANDLE,DWORD*,uintptr_t*,Overlap**,DWORD);
typedef BOOL (*TakeMany)(HANDLE,Entry*,DWORD,DWORD*,DWORD,BOOL);
typedef BOOL (*Modes)(HANDLE,BYTE);
typedef BOOL (*Result)(HANDLE,Overlap*,DWORD*,BOOL);
static Take take;
static HANDLE port;
static DWORD worker(void* unused) {
    (void)unused;
    DWORD bytes;
    uintptr_t key;
    Overlap* ptr;
    return take(port,&bytes,&key,&ptr,3000) && bytes == 41 && key == 0x1122334455667788ULL &&
           (uintptr_t)ptr == 123 ? 0x42 : 1;
}

int main(void) {
    HMODULE k = GetModuleHandleA("kernel32.dll");
    Create create = (Create)GetProcAddress(k,"CreateIoCompletionPort");
    Post post = (Post)GetProcAddress(k,"PostQueuedCompletionStatus");
    take = (Take)GetProcAddress(k,"GetQueuedCompletionStatus");
    TakeMany many = (TakeMany)GetProcAddress(k,"GetQueuedCompletionStatusEx");
    Modes modes = (Modes)GetProcAddress(k,"SetFileCompletionNotificationModes");
    Result result = (Result)GetProcAddress(k,"GetOverlappedResult");
    if (!create || !post || !take || !many || !modes || !result) return 21;
    port = create(INVALID_HANDLE_VALUE,NULL,0,1);
    if (!port || create(INVALID_HANDLE_VALUE,port,1,1) || GetLastError() != 87) return 22;
    DWORD bytes = 77, count = 3;
    uintptr_t key = 123;
    Overlap* ptr = (Overlap*)456;
    if (take(port,&bytes,&key,&ptr,0) || GetLastError() != 258 || ptr || key != 123 || bytes != 77) return 23;
    Entry entries[3];
    if (many(port,entries,0,&count,0,FALSE) || GetLastError() != 87) return 24;
    if (!post(port,0,77,NULL) || !post(port,2,78,(Overlap*)1) || !post(port,3,79,(Overlap*)2)) return 25;
    if (many(port,(Entry*)3,2,&count,0,FALSE) || GetLastError() != 998) return 26;
    if (!many(port,entries,2,&count,0,FALSE) || count != 2 || entries[0].key != 77 ||
        entries[0].bytes || entries[0].request || entries[1].key != 78 || entries[1].bytes != 2 ||
        (uintptr_t)entries[1].request != 1 || entries[1].internal) return 27;
    if (!take(port,&bytes,&key,&ptr,0) || bytes != 3 || key != 79 || (uintptr_t)ptr != 2) return 28;
    if (many(port,entries,3,&count,1,FALSE) || GetLastError() != 258 || count) return 29;
    HANDLE t = CreateThread(NULL,0,worker,NULL,0,NULL);
    if (!t || !post(port,41,0x1122334455667788ULL,(Overlap*)123) ||
        WaitForSingleObject(t,4000) || !GetExitCodeThread(t,&bytes) || bytes != 0x42 || !CloseHandle(t)) return 30;
    HANDLE file = CreateFileA("io.bin",GENERIC_READ | GENERIC_WRITE,3,NULL,CREATE_ALWAYS,0,NULL);
    if (file == INVALID_HANDLE_VALUE || create(file,port,23,0) || GetLastError() != 87 || !CloseHandle(file)) return 31;
    file = CreateFileA("io.bin",GENERIC_READ | GENERIC_WRITE,3,NULL,CREATE_ALWAYS,0x40000000,NULL);
    if (file == INVALID_HANDLE_VALUE || create(file,port,23,0) != port || create(file,port,24,0) ||
        GetLastError() != 87) return 32;
    static Overlap io;
    io.Offset = 7;
    if (!WriteFile(file,"hello",5,NULL,&io) || io.Internal || io.InternalHigh != 5 ||
        !take(port,&bytes,&key,&ptr,100) || ptr != &io || bytes != 5 || key != 23) return 33;
    if (!result(file,&io,&count,TRUE) || count != 5) return 34;
    char data[8];
    if (!ReadFile(file,data,5,NULL,&io) || memcmp(data,"hello",5) ||
        !many(port,entries,3,&count,100,FALSE) || count != 1 || entries[0].request != &io ||
        entries[0].key != 23 || entries[0].bytes != 5) return 35;
    if (!modes(file,1) || !WriteFile(file,"world",5,NULL,&io) ||
        take(port,&bytes,&key,&ptr,0) || GetLastError() != 258) return 36;
    if (!CloseHandle(file) || !DeleteFileA("io.bin") || !CloseHandle(port) ||
        post(port,1,1,NULL) || GetLastError() != 6) return 37;
    printf("completion FIFO=3 worker=42 disk=hello skip=1\n");
    return 0;
}
