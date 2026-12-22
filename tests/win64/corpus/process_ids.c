// Process IDs must agree across the public API, TEB and inherited streams.
typedef unsigned D;
typedef unsigned long long U;
typedef unsigned short W;
typedef void *H;
struct security { D size; H descriptor; D inherit; };
struct process { H process, thread; D pid, tid; };
#define API __declspec(dllimport)
API H OpenProcess(D,int,D);
API D GetProcessId(H);
API D GetCurrentProcessId(void);
API D GetCurrentThreadId(void);
API H GetCurrentThread(void);
API D GetThreadId(H);
API D GetProcessIdOfThread(H);
API H CreateThread(H,U,D (*)(H),H,D,D*);
API int GetExitCodeThread(H,D*);
API H GetCurrentProcess(void);
API const W *GetCommandLineW(void);
API int GetExitCodeProcess(H,D*);
API int CreateProcessW(const W*,W*,H,H,int,D,H,const W*,D*,struct process*);
API D GetLastError(void);
API H GetStdHandle(D);
API int SetStdHandle(D,H);
API D GetFileType(H);
API H CreateNamedPipeW(const W*,D,D,D,D,D,D,H);
API int GetNamedPipeClientProcessId(H,D*);
API int GetNamedPipeServerProcessId(H,D*);
API int CreatePipe(H*,H*,struct security*,D);
API H CreateFileW(const W*,D,D,H,D,D,H);
API int ReadFile(H,H,D,D*,H);
API int WriteFile(H,const void*,D,D*,H);
API D WaitForSingleObject(H,D);
API int CloseHandle(H);

#define CHECK(expr) do { if (!(expr)) return __LINE__; } while (0)
#define OUT ((D)-11)
#define INVALID ((H)-1)
struct record { D self, parent_observed, primary, worker; };
static D thread_entry(H unused) {
    U id;
    __asm__ volatile ("movq %%gs:0x48,%0" : "=r"(id));
    return id==GetCurrentThreadId() && GetThreadId(GetCurrentThread())==id ? (D)id : 0;
}
static D spawn(W *command, D *id, D *tid) {
    D startup[26] = {104};
    struct process p;
    CHECK(CreateProcessW(0,command,0,0,1,0,0,0,startup,&p));
    CHECK(p.pid && p.pid != GetCurrentProcessId() && GetProcessId(p.process) == p.pid);
    CHECK(p.tid && p.tid!=GetCurrentThreadId() && GetThreadId(p.thread)==p.tid);
    CHECK(GetProcessIdOfThread(p.thread)==p.pid);
    CHECK(!GetProcessIdOfThread(p.process) && GetLastError()==6);
    *tid=p.tid;
    H q = OpenProcess(0x1000,0,p.pid);
    CHECK(q && q!=p.process && GetProcessId(q)==p.pid);
    CHECK(WaitForSingleObject(q,0) == ~0u && GetLastError()==5);
    CHECK(WaitForSingleObject(p.process,8000)==0);
    CHECK(CloseHandle(p.process) && CloseHandle(p.thread));
    D code;
    CHECK(GetExitCodeProcess(q,&code) && CloseHandle(q));
    *id = p.pid;
    return code;
}
static D branch(W *command, struct record *result, D count) {
    static struct security sa = {sizeof(sa),0,1};
    H in,out,previous=GetStdHandle(OUT);
    CHECK(CreatePipe(&in,&out,&sa,0));
    CHECK(SetStdHandle(OUT,out) && GetStdHandle(OUT)==out);
    U peb;
    __asm__ volatile ("movq %%gs:0x60,%0" : "=r"(peb));
    U parameters=*(volatile U*)(peb+0x20);
    CHECK(*(volatile H*)(parameters+0x28)==out);
    D child=0,tid=0,code=spawn(command,&child,&tid);
    if (code) return code;
    CHECK(SetStdHandle(OUT,previous) && CloseHandle(out));
    D bytes=0;
    CHECK(ReadFile(in,result,count*sizeof(*result),&bytes,0) && bytes==count*sizeof(*result));
    CHECK(result[count-1].self==child && result[count-1].primary==tid && CloseHandle(in));
    return 0;
}
D entry(void) {
    D self=GetCurrentProcessId();
    U client_id;
    __asm__ volatile ("movq %%gs:0x40,%0" : "=r"(client_id));
    CHECK(client_id==self && GetProcessId(GetCurrentProcess())==self);
    struct record r={self,0,thread_entry(0),0};
    CHECK(r.primary && r.primary!=self);
    D observed=0;
    H worker=CreateThread(0,0,thread_entry,0,0,&r.worker);
    CHECK(worker && r.worker && r.worker!=self && r.worker!=r.primary);
    CHECK(GetThreadId(worker)==r.worker && WaitForSingleObject(worker,5000)==0);
    CHECK(GetExitCodeThread(worker,&observed) && observed==r.worker && CloseHandle(worker));
    H own=OpenProcess(0x1000,0,self);
    CHECK(own && GetProcessId(own)==self && CloseHandle(own));
    CHECK(!OpenProcess(0x1000,0,0) && GetLastError()==87);

    static const W name[]=L"\\\\.\\pipe\\guest-id";
    H server=CreateNamedPipeW(name,3,0,1,256,256,0,0);
    H client=CreateFileW(name,0xc0000000,0,0,3,0,0);
    D reported;
    CHECK(server!=INVALID && client!=INVALID);
    CHECK(GetNamedPipeClientProcessId(server,&reported) && reported==self);
    CHECK(GetNamedPipeServerProcessId(client,&reported) && reported==self);
    CHECK(CloseHandle(client) && CloseHandle(server));

    const W *s=GetCommandLineW();
    while (*s) ++s;
    if (s[-1]=='1' || s[-1]=='2') {
        CHECK(self!=1 && !OpenProcess(0x1000,0,1) && GetLastError()==87);
        if (s[-1]=='1') {
            W grandchild[]=L"pids.exe 2";
            D tid=0,code=spawn(grandchild,&r.parent_observed,&tid);
            if (code) return code;
        }
        D written;
        CHECK(GetFileType(GetStdHandle(OUT))==3 && WriteFile(GetStdHandle(OUT),&r,sizeof(r),&written,0));
        CHECK(written==sizeof(r));
        return 0;
    }

    CHECK(!(self&3));
    struct record first[2], second;
    W child[]=L"pids.exe 1", sibling[]=L"pids.exe 2";
    D code=branch(child,first,2);
    if (code) return code;
    code=branch(sibling,&second,1);
    if (code) return code;
    CHECK(first[0].self==first[1].parent_observed);
    CHECK(first[0].self!=first[1].self && first[0].self!=second.self && first[1].self!=second.self);
    CHECK(!OpenProcess(0x1000,0,first[0].self) && GetLastError()==87);
    struct record report[]={r,first[1],first[0],second};
    D written;
    CHECK(WriteFile(GetStdHandle(OUT),report,sizeof(report),&written,0) && written==sizeof(report));
    return 0;
}
