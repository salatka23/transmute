// Owned Win64 layout and lifetime checks derived from the Tool Help API.
#include "api.h"

typedef struct {
    u32 size, usage, id;
    u64 heap;
    u32 module, threads, parent, priority, flags;
    u16 name[260];
} ProcessW;
typedef struct { u32 fields[11]; char name[260]; } ProcessA;
typedef struct { u32 size, usage, id, owner, priority, delta, flags; } Thread;
typedef struct { u64 size; u32 owner; handle id; u32 flags; } Heap;
typedef struct {
    u32 size, id, owner, global, local;
    handle base;
    u32 bytes;
    handle image;
    u16 name[256], path[260];
} ModuleW;
typedef struct { u64 fields[6]; char name[256], path[260]; } ModuleA;
_Static_assert(sizeof(ProcessW)==568 && sizeof(ProcessA)==304 && sizeof(Thread)==28,"win64 task records");
_Static_assert(sizeof(ModuleW)==1080 && sizeof(ModuleA)==568 && sizeof(Heap)==32,"win64 snapshot records");
static int (*Process32FirstW)(handle,ProcessW*), (*Process32NextW)(handle,ProcessW*);
static int (*Process32First)(handle,ProcessA*), (*Process32Next)(handle,ProcessA*);
static int (*Thread32First)(handle,Thread*), (*Thread32Next)(handle,Thread*);
static int (*Module32FirstW)(handle,ModuleW*), (*Module32NextW)(handle,ModuleW*);
static int (*Module32First)(handle,ModuleA*), (*Module32Next)(handle,ModuleA*);
static int (*Heap32ListFirst)(handle,Heap*), (*Heap32ListNext)(handle,Heap*);
static handle (*CreateToolhelp32Snapshot)(u32,u32);
static int (*GetHandleInformation)(handle,u32*), (*SetHandleInformation)(handle,u32,u32);
static int (*DuplicateHandle)(handle,handle,handle,handle*,u32,int,u32);
static handle (*GetProcessHeap)(void), (*HeapCreate)(u32,u64,u64);
static int (*HeapDestroy)(handle), (*SetThreadPriority)(handle,int);
static u32 (*GetCurrentProcessId)(void), (*ResumeThread)(handle), (*NtClose)(handle);
#define CHECK(x) do { if (!(x)) return __LINE__; } while (0)
#define LOAD(api) do { api=(__typeof__(api))GetProcAddress(k,#api); CHECK(api); } while (0)
#define BAD ((handle)-1)

static int wide(const u16* a,const u16* b) {
    while (*a && *a==*b) ++a, ++b;
    return *a==*b;
}
static int narrow(const char* a,const char* b) {
    while (*a && *a==*b) ++a, ++b;
    return *a==*b;
}
static u32 worker(void* ignored) { (void)ignored; return 42; }

u32 entry(void) {
    handle k=GetModuleHandleW(W("kernel32.dll"));
    LOAD(CreateToolhelp32Snapshot);
    LOAD(Process32FirstW); LOAD(Process32NextW); LOAD(Process32First); LOAD(Process32Next);
    LOAD(Thread32First); LOAD(Thread32Next);
    LOAD(Module32FirstW); LOAD(Module32NextW); LOAD(Module32First); LOAD(Module32Next);
    LOAD(Heap32ListFirst); LOAD(Heap32ListNext);
    LOAD(GetHandleInformation); LOAD(SetHandleInformation); LOAD(DuplicateHandle);
    LOAD(GetProcessHeap); LOAD(HeapCreate); LOAD(HeapDestroy);
    LOAD(GetCurrentProcessId); LOAD(SetThreadPriority); LOAD(ResumeThread);
    k=GetModuleHandleW(W("ntdll.dll")); LOAD(NtClose);
    const u32 pid=GetCurrentProcessId(), tid=GetCurrentThreadId();
    CHECK(CreateToolhelp32Snapshot(8,pid+999)==BAD);
    handle dll=LoadLibraryW(W("late64.dll"));
    const handle self=GetModuleHandleW(0), normal=GetProcessHeap(), extra=HeapCreate(0,0,0);
    CHECK(dll && self && extra && normal && normal!=extra);
    // Compare the image size against its mapped PE optional header.
    const u8* pe=(const u8*)dll+*(const u32*)((const u8*)dll+60);
    const u32 size=*(const u32*)(pe+24+56);
    u32 other=0, flags=0;
    handle task=CreateThread(0,0,worker,0,4,&other);
    CHECK(task && other && SetThreadPriority(task,2));
    handle h=CreateToolhelp32Snapshot(0x8000000f,pid);
    CHECK(h!=BAD && GetHandleInformation(h,&flags) && flags==1);
    handle p=GetCurrentProcess(), alias=0;
    CHECK(DuplicateHandle(p,h,p,&alias,0,0,2) && alias && alias!=h);
    CHECK(GetHandleInformation(alias,&flags) && !flags);
    CHECK(SetHandleInformation(h,2,2) && !CloseHandle(h) && GetLastError()==6);
    CHECK(NtClose(h)==0xc0000235 && SetHandleInformation(h,2,0));
    CHECK(ResumeThread(task)==1 && !WaitForSingleObject(task,10000));
    CHECK(CloseHandle(task) && FreeLibrary(dll) && HeapDestroy(extra));
    CHECK(!GetModuleHandleW(W("late64.dll")));
    // Frozen entries outlive each resource. Cursors advance independently.
    ProcessW w; w.size=0;
    CHECK(!Process32FirstW(h,&w));
    w.size=sizeof(w);
    CHECK(Process32FirstW(h,&w) && w.id==pid && !w.parent && w.threads==2 && w.priority==8);
    CHECK(wide(w.name,W("snapshots.exe")) && !w.usage && !w.heap && !w.flags);
    CHECK(!Process32NextW(h,&w) && GetLastError()==18);
    ProcessA a; a.fields[0]=sizeof(a);
    CHECK(Process32First(alias,&a) && narrow(a.name,"snapshots.exe"));
    CHECK(!Process32Next(h,&a) && GetLastError()==18);
    Thread t; t.size=sizeof(t);
    CHECK(Thread32First(h,&t) && t.id==tid && t.owner==pid && t.priority==8);
    Heap heap; heap.size=sizeof(heap);
    CHECK(Heap32ListFirst(h,&heap) && heap.id==normal && heap.owner==pid && heap.flags==1);
    CHECK(Thread32Next(alias,&t) && t.id==other && t.owner==pid && t.priority==10);
    CHECK(!Thread32Next(h,&t) && GetLastError()==18);
    int seen=0;
    while (Heap32ListNext(h,&heap)) if (heap.id==extra && !heap.flags) ++seen;
    CHECK(seen==1 && GetLastError()==18);
    ModuleW m; m.size=sizeof(m);
    CHECK(Module32FirstW(h,&m) && m.image==self && m.base==self && m.owner==pid);
    CHECK(wide(m.name,W("snapshots.exe")) && m.bytes && m.id==1 && m.local==0xffff && m.global==0xffff);
    CHECK(!Module32NextW(h,0));
    seen=0;
    while (Module32NextW(h,&m)) {
        CHECK(m.base==m.image && m.owner==pid);
        if (m.image==dll) {
            CHECK(m.bytes==size && wide(m.name,W("late64.dll")));
            CHECK(m.path[0]=='C' && m.path[1]==':' && m.path[2]=='\\');
            ++seen;
        }
    }
    CHECK(seen==1 && GetLastError()==18 && CloseHandle(h));
    CHECK(!Thread32First(h,&t) && GetLastError()==6);
    ModuleA n; n.fields[0]=sizeof(n);
    CHECK(Module32First(alias,&n) && narrow(n.name,"snapshots.exe"));
    seen=0;
    while (Module32Next(alias,&n)) seen+=narrow(n.name,"late64.dll");
    CHECK(seen==1 && !NtClose(alias));
    h=CreateToolhelp32Snapshot(15,0);
    CHECK(h!=BAD && Process32FirstW(h,&w) && w.threads==1);
    CHECK(Thread32First(h,&t) && t.id==tid && !Thread32Next(h,&t));
    CHECK(Heap32ListFirst(h,&heap));
    do { CHECK(heap.id!=extra); } while (Heap32ListNext(h,&heap));
    CHECK(Module32FirstW(h,&m));
    do { CHECK(m.image!=dll); } while (Module32NextW(h,&m));
    CHECK(CloseHandle(h));
    h=CreateToolhelp32Snapshot(2,0x76543210);
    CHECK(h!=BAD && !Thread32First(h,&t) && GetLastError()==18);
    CHECK(Process32FirstW(h,&w) && w.id==pid && CloseHandle(h));
    CHECK(PRINT("Toolhelp frozen processes, threads, heaps and modules OK\n"));
    return 0;
}
