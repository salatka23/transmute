// Check parent/child identities with an already created, unstarted PE.
// All synchronization is guest pipes and the child's own primary handle.
#include "api.h"
struct security { u32 size; handle descriptor; u32 inherit; };
struct startup { u32 size; u8 pad[56]; u32 flags; u64 extra[2]; handle in,out,err; };
struct process { handle process,thread; u32 pid,tid; };
typedef struct { u32 fields[11]; u16 name[260]; u32 tail; } Process;
typedef struct { u32 size, usage, id, owner, priority, delta, flags; } Thread;
IMPORT int CreateProcessW(const u16*,u16*,void*,void*,int,u32,void*,const u16*,struct startup*,struct process*);
IMPORT const u16* GetCommandLineW(void);
IMPORT int CreatePipe(handle*,handle*,struct security*,u32);
IMPORT int PeekNamedPipe(handle,void*,u32,u32*,u32*,u32*);
IMPORT int GetExitCodeProcess(handle,u32*);
static u32 (*GetCurrentProcessId)(void), (*ResumeThread)(handle);
static handle (*OpenProcess)(u32,int,u32);
static int (*QueryFullProcessImageNameW)(handle,u32,u16*,u32*);
static int (*IsWow64Process2)(handle,u16*,u16*);
static int (*CreateProcessA)(const char*,char*,void*,void*,int,u32,void*,const char*,struct startup*,struct process*);
static int (*DuplicateHandle)(handle,handle,handle,handle*,u32,int,u32);
static int (*TerminateProcess)(handle,u32);
static int (*K32EnumProcesses)(u32*,u32,u32*);
static u32 (*K32GetModuleFileNameExW)(handle,handle,u16*,u32);
static u32 (*K32GetModuleBaseNameW)(handle,handle,u16*,u32);
static handle (*CreateToolhelp32Snapshot)(u32,u32);
static int (*Process32FirstW)(handle,Process*), (*Process32NextW)(handle,Process*);
static int (*Thread32First)(handle,Thread*), (*Thread32Next)(handle,Thread*);
#define CHECK(expr) do { if (!(expr)) return __LINE__; } while (0)
#define LOAD(api) do { api=(__typeof__(api))GetProcAddress(k,#api); CHECK(api); } while (0)
#define BAD ((handle)-1)
#define CHILD W("sub Ω.exe")
#define PATH W("C:\\sub Ω.exe")
static int same(const u16* a,const u16* b) {
    while (*a && *a==*b) ++a, ++b;
    return *a==*b;
}
static u16 env[60000];

u32 entry(u64 mode) {
    handle k=GetModuleHandleW(W("kernel32"));
    LOAD(GetCurrentProcessId); LOAD(CreateToolhelp32Snapshot);
    LOAD(Process32FirstW); LOAD(Process32NextW); LOAD(Thread32First); LOAD(Thread32Next);
    const u32 self=GetCurrentProcessId();
    const u16* s=GetCommandLineW();
    while (*s) ++s;
    Process row;
    row.fields[0]=sizeof(row);
    if (s[-1]=='T') {
        handle list=CreateToolhelp32Snapshot(2,0);
        CHECK(list!=BAD && Process32FirstW(list,&row) && row.fields[2]==self);
        CHECK(same(row.name,CHILD) && row.fields[8]!=self && row.fields[8]);
        CHECK(CloseHandle(list));
        u32 message[3]={self,GetCurrentThreadId(),row.fields[8]}, done=0;
        CHECK(WriteFile(GetStdHandle((u32)-11),message,12,&done,0) && done==12);
        return 0x13572468;
    }
    LOAD(ResumeThread); LOAD(OpenProcess); LOAD(QueryFullProcessImageNameW); LOAD(IsWow64Process2);
    LOAD(CreateProcessA); LOAD(DuplicateHandle); LOAD(TerminateProcess);
    LOAD(K32EnumProcesses); LOAD(K32GetModuleFileNameExW); LOAD(K32GetModuleBaseNameW);
    struct security sa={sizeof(sa),0,1};
    handle reader,writer;
    CHECK(CreatePipe(&reader,&writer,&sa,0));
    struct startup si={0}; si.size=sizeof(si); si.flags=0x100; si.out=writer;
    struct process pi;
    u16 command[]=L"\"guest alias\" T";
    char alias[]="\"guest alias\" T";
    // Larger than the launch channel. Resume must never block behind an
    // environment transfer waiting on the same thread.
    for (u32 j=0;j<3;++j) {
        u16* part=env+j*19000;
        part[0]=(u16)('A'+j); part[1]='=';
        for (u32 i=2;i<18999;++i) part[i]='x';
    }
    if (mode==1) {
        CHECK(CreateProcessA("sub \xce\xa9.exe",alias,0,0,1,0x08000404,env,0,&si,&pi));
    } else {
        CHECK(CreateProcessW(CHILD,command,0,0,1,0x08000404,env,0,&si,&pi));
    }
    CHECK(CloseHandle(writer) && pi.pid!=self && pi.tid!=pi.pid);
    handle list=CreateToolhelp32Snapshot(6,0), limited=OpenProcess(0x1000,0,pi.pid);
    CHECK(list!=BAD && limited);
    u32 count=260,bytes=0;
    u16 path[260],machine=1,native=1;
    CHECK(QueryFullProcessImageNameW(limited,0,path,&count) && same(path,PATH));
    CHECK(K32GetModuleFileNameExW(pi.process,0,path,260)==count && same(path,PATH));
    CHECK(K32GetModuleBaseNameW(pi.process,0,path,260) && same(path,CHILD));
    CHECK(IsWow64Process2(limited,&machine,&native) && !machine && native==0x8664);
    u32 pids[5]={0};
    CHECK(K32EnumProcesses(pids,sizeof(pids),&bytes) && bytes==8 && pids[0]==self && pids[1]==pi.pid);
    CHECK(WaitForSingleObject(pi.thread,30)==258 && WaitForSingleObject(pi.process,0)==258);
    CHECK(PeekNamedPipe(reader,0,0,0,&bytes,0) && !bytes);
    u32 status;
    CHECK(GetExitCodeProcess(pi.process,&status) && status==259);
    if (mode==3) {
        // Abandon an unstarted guest. Closing both handles must not leak
        // the launcher, even when the owner waits for all descendants.
        CHECK(CloseHandle(reader) && CloseHandle(pi.process) && CloseHandle(pi.thread));
        CHECK(CloseHandle(limited) && CloseHandle(list));
        return PRINT("suspended child image and snapshot OK\n") ? 0 : 126;
    }
    if (mode==2) {
        CHECK(TerminateProcess(pi.process,0x8642ace0));
    } else {
        handle limited_thread,copy,p=GetCurrentProcess();
        CHECK(DuplicateHandle(p,pi.thread,p,&limited_thread,0x40,0,0));
        CHECK(ResumeThread(limited_thread)==0xffffffff && GetLastError()==5);
        CHECK(CloseHandle(limited_thread));
        CHECK(DuplicateHandle(p,pi.thread,p,&copy,0,0,2));
        CHECK(ResumeThread(copy)==1 && CloseHandle(copy));
        u32 message[3]={0};
        CHECK(ReadFile(reader,message,12,&bytes,0) && bytes==12);
        CHECK(message[0]==pi.pid && message[1]==pi.tid && message[2]==self);
    }
    CHECK(WaitForSingleObject(pi.process,10000)==0 && WaitForSingleObject(pi.thread,0)==0);
    CHECK(GetExitCodeProcess(pi.process,&status) && status==(mode==2 ? 0x8642ace0 : 0x13572468));
    CHECK(CloseHandle(reader) && CloseHandle(pi.process) && CloseHandle(pi.thread) && CloseHandle(limited));
    CHECK(K32EnumProcesses(pids,sizeof(pids),&bytes) && bytes==4 && pids[0]==self);
    CHECK(Process32FirstW(list,&row) && row.fields[2]==self);
    CHECK(Process32NextW(list,&row) && row.fields[2]==pi.pid && row.fields[8]==self && same(row.name,CHILD));
    CHECK(!Process32NextW(list,&row) && GetLastError()==18);
    Thread t; t.size=sizeof(t);
    CHECK(Thread32First(list,&t) && t.id==GetCurrentThreadId());
    CHECK(Thread32Next(list,&t) && t.id==pi.tid && t.owner==pi.pid);
    CHECK(!Thread32Next(list,&t) && GetLastError()==18 && CloseHandle(list));
    return PRINT("suspended child image and snapshot OK\n") ? 0 : 126;
}
