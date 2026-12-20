#include "compat.h"
#include "exceptions.h"

API void Sleep(DWORD);

typedef HANDLE (*CreateMapping)(HANDLE,void*,DWORD,DWORD,DWORD,const WCHAR*);
typedef HANDLE (*OpenMapping)(DWORD,BOOL,const WCHAR*);
typedef void* (*MapAt)(HANDLE,DWORD,DWORD,DWORD,size_t,void*);
typedef BOOL (*FlushView)(const void*,size_t);
typedef BOOL (*FlushCode)(HANDLE,const void*,size_t);
typedef size_t (*Query)(const void*,void*,size_t);
typedef const WCHAR* (*Command)(void);
typedef BOOL (*Process)(const WCHAR*,WCHAR*,void*,void*,BOOL,DWORD,void*,const WCHAR*,void*,void*);
typedef BOOL (*ExitCode)(HANDLE,DWORD*);
typedef DWORD (*Generated)(void);

static const WCHAR name[] = L"Local\\Transmute раздел Ω";
static const WCHAR command[] = L"worker.exe child";

static int hot(const BYTE* page, DWORD answer) {
    for (unsigned i = 0; i < 32; ++i)
        if (((Generated)page)() != answer) return 0;
    return 1;
}

static int disk_test(FlushView flush) {
    HANDLE file = CreateFileA("mapped.bin",GENERIC_READ | GENERIC_WRITE,7,NULL,CREATE_ALWAYS,0,NULL);
    if (file == INVALID_HANDLE_VALUE) return 41;
    DWORD done;
    if (!WriteFile(file,"hello",5,&done,NULL) || done != 5) return 42;
    HANDLE map = CreateFileMappingA(file,NULL,PAGE_READWRITE,0,0x12000,NULL);
    if (!map || !CloseHandle(file)) return 43;
    BYTE* whole = MapViewOfFile(map,2,0,0,0);
    const BYTE* alias = MapViewOfFile(map,4,0,65536,0);
    BYTE* copy = MapViewOfFile(map,1,0,65536,0);
    if (!whole || !alias || !copy || !CloseHandle(map) || memcmp(whole,"hello",5)) return 44;
    for (unsigned i = 0; i < 8; ++i) whole[65536+4093+i] = (BYTE)('1'+i);
    if (memcmp(alias+4093,"12345678",8)) return 45;
    copy[4093] = 'Z';
    if (alias[4093] != '1' || !flush(whole+65536+4093,8) || !flush(copy,0)) return 46;
    if (!UnmapViewOfFile(whole) || memcmp(alias+4093,"12345678",8) ||
        !UnmapViewOfFile(alias) || !UnmapViewOfFile(copy)) return 47;
    if (UnmapViewOfFile(copy) || GetLastError() != 487 || MapViewOfFile(map,4,0,0,0) ||
        GetLastError() != 6 || flush(alias,1) || GetLastError() != 487) return 48;
    return 0;
}

// Both guest processes race real LOCK INC operations on the same backing
// page. Exchange the readiness flags independently before starting the count.
static int contend(BYTE* page, unsigned side) {
    volatile LONG* state = (volatile LONG*)(page+8200);
    InterlockedExchange(&state[side],1);
    unsigned attempts = 0;
    while (!state[1-side] && ++attempts < 5000) Sleep(1);
    if (!state[1-side]) return 0;
    for (unsigned i = 0; i < 20000; ++i) InterlockedIncrement(&state[2]);
    return 1;
}

static int child(OpenMapping open, FlushCode publish) {
    HANDLE map = open(6,FALSE,name);
    if (!map) return 61;
    BYTE* rw = MapViewOfFile(map,2,0,0,0);
    if (!rw || !CloseHandle(map) || *(DWORD*)(rw+8192) != 0x11223344 ||
        rw[0] != 0xb8 || rw[1] != 42 || rw[5] != 0xc3) return 62;
    *(DWORD*)(rw+8192) = 0x55667788;
    rw[1] = 91;
    if (!contend(rw,1)) return 64;
    if (!publish(GetCurrentProcess(),rw,6) || !UnmapViewOfFile(rw)) return 63;
    return 37;
}

int main(void) {
    HMODULE k = GetModuleHandleA("kernel32.dll");
    CreateMapping create = (CreateMapping)GetProcAddress(k,"CreateFileMappingW");
    OpenMapping open = (OpenMapping)GetProcAddress(k,"OpenFileMappingW");
    MapAt map_at = (MapAt)GetProcAddress(k,"MapViewOfFileEx");
    FlushView flush = (FlushView)GetProcAddress(k,"FlushViewOfFile");
    FlushCode publish = (FlushCode)GetProcAddress(k,"FlushInstructionCache");
    Query query = (Query)GetProcAddress(k,"VirtualQuery");
    Command line = (Command)GetProcAddress(k,"GetCommandLineW");
    Process launch = (Process)GetProcAddress(k,"CreateProcessW");
    ExitCode status = (ExitCode)GetProcAddress(k,"GetExitCodeProcess");
    if (!create || !open || !map_at || !flush || !publish || !query || !line || !launch || !status) return 21;
    if (!wcscmp(line(),command)) return child(open,publish);
    const int disk = disk_test(flush);
    if (disk) return disk;
    if (open(4,FALSE,name) || GetLastError() != 2) return 22;
    HANDLE map = create(INVALID_HANDLE_VALUE,NULL,0x40,0,0x10000,name);
    if (!map || GetLastError()) return 23;
    HANDLE other = create(INVALID_HANDLE_VALUE,NULL,PAGE_READONLY,0,1,name);
    if (!other || GetLastError() != 183 || !CloseHandle(other)) return 24;
    if (open(4,FALSE,L"Local\\transmute раздел Ω") || GetLastError() != 2) return 25;
    BYTE* rw = MapViewOfFile(map,2,0,0,0);
    const BYTE* rx = MapViewOfFile(map,0x24,0,0,4096);
    if (!rw || !rx || !CloseHandle(map) || ((uintptr_t)rw & 65535) || ((uintptr_t)rx & 65535)) return 26;
    DWORD old;
    uintptr_t info[6];
    if (query(rx,info,sizeof info) != sizeof info || ((DWORD*)info)[10] != 0x40000 ||
        ((DWORD*)info)[9] != 0x20 || ((DWORD*)info)[4] != 0x20) return 27;
    if (VirtualProtect((void*)rx,4096,PAGE_READWRITE,&old) || GetLastError() != 5) return 28;
    if (!VirtualProtect((void*)rx,4096,PAGE_READONLY,&old) || old != 0x20 ||
        !VirtualProtect((void*)rx,4096,0x20,&old) || old != PAGE_READONLY) return 29;
    *(DWORD*)(rw+8192) = 0x11223344;
    rw[0] = 0xb8; rw[1] = 42; rw[5] = 0xc3; // mov eax,42; ret
    if (!publish(GetCurrentProcess(),rw,6) || !hot(rx,42)) return 30;

    static struct { DWORD cb; BYTE padding[100]; } startup = {104,{0}};
    static struct { HANDLE process, thread; DWORD pid, tid; } pi;
    static WCHAR args[] = L"worker.exe child";
    if (!launch(L"C:\\worker.exe",args,NULL,NULL,FALSE,0x08000000,NULL,NULL,&startup,&pi)) return 31;
    if (!contend(rw,0)) return 51;
    if (WaitForSingleObject(pi.process,15000) != 0) return 32;
    DWORD code;
    if (!status(pi.process,&code) || !CloseHandle(pi.thread) || !CloseHandle(pi.process)) return 33;
    if (code != 37) return code ? (int)code : 34;
    if (*(DWORD*)(rw+8208) != 40000) {
        printf("lost updates, count=%lu\n",*(DWORD*)(rw+8208));
        return 52;
    }
    if (*(DWORD*)(rw+8192) != 0x55667788 || !hot(rx,91)) return 35;
    // Replace the writer's VA, leaving the hot RX alias in place. Publishing
    // through the RW address must also retire cached translations on RX.
    HANDLE writer = open(2,FALSE,name);
    if (!writer || !UnmapViewOfFile(rw) || map_at(writer,2,0,0,0,rw) != rw ||
        !CloseHandle(writer) || rw[1] != 91) return 38;
    rw[1] = 7;
    if (!publish(GetCurrentProcess(),rw,6) || !hot(rx,7)) return 39;
    if (!UnmapViewOfFile(rw) || !UnmapViewOfFile(rx) ||
        open(4,FALSE,name) || GetLastError() != 2) return 36;
    printf("disk=12345678 named=55667788 child=37 code=42,91,7 count=40000\n");
    return 0;
}
