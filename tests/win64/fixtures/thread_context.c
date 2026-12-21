#include "api.h"

// Public AMD64 CONTEXT byte offsets. Deliberately keep the wire image
// independent of the runtime's C++ representation and of host register sizes.
typedef __declspec(align(16)) union {
    u8 bytes[0x4d0];
    u32 d[0x4d0/4];
    u64 q[0x4d0/8];
} Context;
_Static_assert(sizeof(Context)==0x4d0 && _Alignof(Context)==16,"AMD64 context");
#define FLAGS(c) ((c).d[0x30/4])
#define MXCSR(c) ((c).d[0x34/4])
#define EFLAGS(c) ((c).d[0x44/4])
#define RCX(c) ((c).q[0x80/8])
#define RSP(c) ((c).q[0x98/8])
#define RIP(c) ((c).q[0xf8/8])
#define XMM13(c) ((c).q[(0x1a0+13*16)/8])
#define CHECK(test) do { if (!(test)) return __LINE__; } while (0)
#define LOAD(api) do { api=(__typeof__(api))GetProcAddress(k,#api); CHECK(api); } while (0)

static handle (*OpenThread)(u32,int,u32);
static int (*GetThreadContext)(handle,Context*);
static int (*SetThreadContext)(handle,const Context*);
static u32 (*SuspendThread)(handle), (*ResumeThread)(handle);
static Context first, second;
static volatile u64 seen;
static volatile u32 progress, finish;
static const u64 signature=0xabcd0123ee445566ull;

static u32 initial(void* argument) {
    u64 value;
    __asm__ volatile ("movq %%xmm13,%0":"=r"(value));
    seen=value;
    return (u32)(u64)argument;
}

static u32 running(void* unused) {
    (void)unused;
    while (!finish) ++progress;
    return 99;
}

static u32 suspend_self(void* unused) {
    (void)unused;
    progress=1;
    return SuspendThread(GetCurrentThread())==0 ? 123 : 1;
}

int entry(void) {
    handle k=GetModuleHandleW(W("kernel32"));
    LOAD(OpenThread);
    LOAD(SuspendThread);
    LOAD(ResumeThread);
    LOAD(GetThreadContext);
    LOAD(SetThreadContext);
    u32 id=0,rc=0;
    handle task=CreateThread(0,0,initial,(void*)0x1234,4,&id);
    handle reader=OpenThread(8,0,id), writer=OpenThread(16,0,id), control=OpenThread(2,0,id);
    CHECK(task && reader && writer && control);
    CHECK(SuspendThread(0)==~0u && GetLastError()==6);
    CHECK(SuspendThread(reader)==~0u && GetLastError()==5);
    CHECK(ResumeThread(writer)==~0u && GetLastError()==5);
    FLAGS(first)=0x10000f;
    CHECK(!SetThreadContext(reader,&first) && GetLastError()==5);
    CHECK(!GetThreadContext(writer,&first) && GetLastError()==5);
    CHECK(!GetThreadContext(reader,0) && GetLastError()==998);
    CHECK(SuspendThread(control)==1 && SuspendThread(control)==2);
    CHECK(GetThreadContext(reader,&first));
    CHECK(RCX(first)==0x1234 && RIP(first)==(u64)initial && (RSP(first)&15)==8);
    CHECK(EFLAGS(first)==0x202 && MXCSR(first)==0x1f80 && !XMM13(first));
    CHECK(first.bytes[0x38]==0x33 && first.bytes[0x42]==0x2b);
    // Request just the integer group. RSP belongs to CONTROL.
    RSP(second)=RIP(second)=XMM13(second)=~0ull;
    FLAGS(second)=0x100002;
    CHECK(GetThreadContext(reader,&second) && RCX(second)==0x1234);
    CHECK(RSP(second)==~0ull && RIP(second)==~0ull && XMM13(second)==~0ull);
    RCX(second)=0x86fe;
    CHECK(SetThreadContext(writer,&second));
    FLAGS(first)=0x100008;
    XMM13(first)=signature;
    CHECK(SetThreadContext(writer,&first));
    FLAGS(first)=0x100001;
    EFLAGS(first)=0x3001; // IOPL must stay zero and user mode keeps IF.
    CHECK(SetThreadContext(writer,&first));
    FLAGS(first)=0x10000f;
    CHECK(GetThreadContext(reader,&first));
    CHECK(RCX(first)==0x86fe && RIP(first)==(u64)initial && (RSP(first)&15)==8);
    CHECK(EFLAGS(first)==0x203 && XMM13(first)==signature);
    FLAGS(first)=2;
    CHECK(!SetThreadContext(writer,&first) && GetLastError()==87);
    CHECK(ResumeThread(control)==3 && ResumeThread(control)==2);
    CHECK(WaitForSingleObject(task,0)==258 && !seen);
    CHECK(ResumeThread(control)==1 && !WaitForSingleObject(task,5000));
    CHECK(GetExitCodeThread(task,&rc) && rc==0x86fe && seen==signature);
    FLAGS(first)=0x100003;
    CHECK(!GetThreadContext(reader,&first) && GetLastError()==5);
    CHECK(CloseHandle(reader) && CloseHandle(writer) && CloseHandle(control) && CloseHandle(task));

    // GetThreadContext is a rendezvous. Once it succeeds the target cannot
    // retire another instruction until its final matching resume.
    task=CreateThread(0,0,running,0,0,&id);
    CHECK(task);
    while (!progress) {}
    CHECK(SuspendThread(task)==0 && GetThreadContext(task,&first));
    CHECK(RIP(first)>=(u64)running && RIP(first)<(u64)running+256);
    u32 snapshot=progress;
    CHECK(SuspendThread(task)==1 && ResumeThread(task)==2);
    FLAGS(second)=0x100003;
    CHECK(GetThreadContext(task,&second) && RIP(first)==RIP(second) && RSP(first)==RSP(second));
    CHECK(progress==snapshot && !finish);
    finish=1;
    CHECK(ResumeThread(task)==1 && !WaitForSingleObject(task,5000));
    CHECK(GetExitCodeThread(task,&rc) && rc==99 && CloseHandle(task));

    // Self-suspension takes effect on return from the guest service.
    progress=0;
    task=CreateThread(0,0,suspend_self,0,0,&id);
    CHECK(task);
    while (!progress) {}
    u32 previous;
    do { previous=ResumeThread(task); } while (previous==0);
    CHECK(previous==1 && !WaitForSingleObject(task,5000));
    CHECK(GetExitCodeThread(task,&rc) && rc==123 && CloseHandle(task));
    return PRINT("Win64 thread contexts OK\n") ? 0 : 1;
}
