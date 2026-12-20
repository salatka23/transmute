#include "api.h"

typedef struct { u16 group; u8 number, reserved; } Cpu;
typedef struct { u64 mask; u16 group, reserved[3]; } Affinity;
_Static_assert(sizeof(Cpu)==4 && sizeof(Affinity)==16,"Win64 processor layouts");
static handle (*OpenThread)(u32,int,u32);
static u32 (*GetCurrentProcessId)(void);
static u32 (*GetThreadId)(handle);
static u32 (*GetProcessIdOfThread)(handle);
static int (*SetThreadDescription)(handle,const u16*);
static int (*GetThreadDescription)(handle,u16**);
static handle (*LocalFree)(handle);
static int (*GetHandleInformation)(handle,u32*);
static u32 (*ResumeThread)(handle);
static int (*DuplicateHandle)(handle,handle,handle,handle*,u32,int,u32);
static u32 (*SetThreadIdealProcessor)(handle,u32);
static int (*SetThreadIdealProcessorEx)(handle,const Cpu*,Cpu*);
static int (*GetThreadIdealProcessorEx)(handle,Cpu*);
static u64 (*SetThreadAffinityMask)(handle,u64);
static int (*GetThreadGroupAffinity)(handle,Affinity*);
static int (*SetThreadGroupAffinity)(handle,const Affinity*,Affinity*);
#define CHECK(expr) do { if (!(expr)) return __LINE__; } while (0)
#define LOAD(api) do { api=(__typeof__(api))GetProcAddress(k,#api); CHECK(api); } while (0)

static int equal(const u16* a,const u16* b) {
    if (!a) return 0;
    while (*a && *a==*b) ++a,++b;
    return *a==*b;
}

static u32 worker(void* id) {
    handle self=GetCurrentThread();
    u16* title=0;
    Cpu cpu;
    Affinity set;
    CHECK(GetCurrentThreadId()==*(u32*)id && GetThreadId(self)==*(u32*)id);
    CHECK(GetProcessIdOfThread(self)==GetCurrentProcessId());
    CHECK(!GetThreadDescription(self,&title) && equal(title,W("decoder Ω 🚀")));
    CHECK(!LocalFree(title));
    CHECK(!SetThreadDescription(self,W("finished")));
    CHECK(GetThreadIdealProcessorEx(self,&cpu) && cpu.number==5);
    CHECK(GetThreadGroupAffinity(self,&set) && set.mask==0xa0 && !set.group);
    u64 processor;
    __asm__ volatile ("rdpid %0":"=r"(processor));
    CHECK(processor==5);
    return 0x37a71;
}

int entry(void) {
    handle k=GetModuleHandleW(W("kernel32"));
    LOAD(OpenThread); LOAD(GetCurrentProcessId); LOAD(GetThreadId); LOAD(GetProcessIdOfThread);
    LOAD(SetThreadDescription); LOAD(GetThreadDescription); LOAD(LocalFree); LOAD(ResumeThread);
    LOAD(GetHandleInformation); LOAD(DuplicateHandle); LOAD(SetThreadIdealProcessor);
    LOAD(GetThreadIdealProcessorEx); LOAD(SetThreadIdealProcessorEx);
    LOAD(GetThreadGroupAffinity); LOAD(SetThreadGroupAffinity); LOAD(SetThreadAffinityMask);

    u32 id=0,flags=0,exit=0;
    u16* copy=0;
    handle main=OpenThread(0x800,0,GetCurrentThreadId());
    CHECK(main && GetThreadId(main)==GetCurrentThreadId() && GetProcessIdOfThread(main)==GetCurrentProcessId());
    CHECK(!GetThreadDescription(main,&copy) && equal(copy,W("")) && !LocalFree(copy));
    CHECK(CloseHandle(main) && !GetThreadId(main) && GetLastError()==6);
    CHECK(!OpenThread(0x800,0,GetCurrentProcessId()) && GetLastError()==87);

    handle original=CreateThread(0,0,worker,&id,4,&id);
    CHECK(original && id && GetThreadId(original)==id);
    handle reader=OpenThread(0x800,1,id), writer=OpenThread(0x400,0,id);
    handle control=OpenThread(0x100022,0,id), alias=0;
    CHECK(reader && writer && control && GetHandleInformation(reader,&flags) && (flags&1));
    CHECK(GetHandleInformation(writer,&flags) && !flags);
    CHECK(GetThreadId(reader)==id && GetProcessIdOfThread(reader)==GetCurrentProcessId());
    CHECK(!GetProcessIdOfThread(writer) && GetLastError()==5);
    CHECK(ResumeThread(reader)==~0u && GetLastError()==5);
    CHECK(WaitForSingleObject(reader,0)==~0u && GetLastError()==5);
    CHECK(!DuplicateHandle(GetCurrentProcess(),reader,GetCurrentProcess(),&alias,0x20,0,0) && GetLastError()==5);
    CHECK(!SetThreadDescription(writer,W("decoder Ω 🚀")));
    SetLastError(0x1122);
    CHECK(SetThreadDescription(reader,W("denied"))<0 && GetLastError()==0x1122);
    CHECK(GetThreadDescription(writer,&copy)<0 && GetLastError()==0x1122);
    CHECK(GetThreadDescription(reader,(u16**)1)<0);
    CHECK(!GetThreadDescription(reader,&copy) && equal(copy,W("decoder Ω 🚀")));
    copy[0]='X';
    CHECK(!LocalFree(copy));

    Cpu prior,next={0,5,0},observed;
    CHECK(GetThreadIdealProcessorEx(reader,&prior) && !prior.group && prior.number<8 && !prior.reserved);
    CHECK(SetThreadIdealProcessor(control,64)==prior.number);
    CHECK(SetThreadIdealProcessor(reader,3)==~0u && GetLastError()==5);
    CHECK(SetThreadIdealProcessor(control,8)==~0u && GetLastError()==87);
    CHECK(SetThreadIdealProcessor(control,2)==prior.number);
    CHECK(SetThreadIdealProcessorEx(control,&next,&observed) && !observed.group && observed.number==2);
    CHECK(SetThreadIdealProcessor(control,64)==5);
    next.group=1;
    CHECK(!SetThreadIdealProcessorEx(control,&next,0) && GetLastError()==87);
    next=(Cpu){0,6,0};
    CHECK(!SetThreadIdealProcessorEx(control,&next,(Cpu*)1) && GetLastError()==998);
    CHECK(GetThreadIdealProcessorEx(reader,&observed) && observed.number==5);

    Affinity a={0xa0,0,{0}},old;
    CHECK(SetThreadAffinityMask(original,0xf0)==255);
    CHECK(!SetThreadGroupAffinity(reader,&a,0) && GetLastError()==5);
    CHECK(SetThreadGroupAffinity(control,&a,&old) && old.mask==0xf0 && !old.group && !old.reserved[2]);
    a.mask=0x100;
    CHECK(!SetThreadGroupAffinity(control,&a,0) && GetLastError()==87);
    a.mask=0x41;
    CHECK(!SetThreadGroupAffinity(control,&a,(Affinity*)1) && GetLastError()==998);
    CHECK(CloseHandle(original) && CloseHandle(writer));
    CHECK(ResumeThread(control)==1 && WaitForSingleObject(control,5000)==0);
    CHECK(GetExitCodeThread(reader,&exit) && exit==0x37a71);
    CHECK(!GetThreadDescription(reader,&copy) && equal(copy,W("finished")) && !LocalFree(copy));
    CHECK(GetThreadId(reader)==id && CloseHandle(control) && CloseHandle(reader));
    CHECK(!OpenThread(0x800,0,id) && GetLastError()==87);
    return PRINT("Thread handles, names and virtual processor preferences OK\n") ? 0 : 99;
}
