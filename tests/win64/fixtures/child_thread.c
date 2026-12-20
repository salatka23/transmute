// An explicit ExitThread on the child primary releases thread waiters
// while another thread can still receive input and set the process code.
#include "api.h"

struct security { u32 size; handle descriptor; u32 inherit; };
struct startup { u32 size; u8 pad[56]; u32 flags; u64 extra[2]; handle in,out,err; };
struct process { handle process,thread; u32 pid,tid; };
IMPORT int CreateProcessW(const u16*,u16*,void*,void*,int,u32,void*,const u16*,struct startup*,struct process*);
IMPORT const u16* GetCommandLineW(void);
IMPORT int CreatePipe(handle*,handle*,struct security*,u32);
IMPORT int GetExitCodeProcess(handle,u32*);
IMPORT u32 GetThreadId(handle);
IMPORT __declspec(noreturn) void ExitThread(u32);
IMPORT int DuplicateHandle(handle,handle,handle,handle*,u32,int,u32);
IMPORT u32 WaitForMultipleObjects(u32,const handle*,int,u32);
#define CHECK(ok) do { if (!(ok)) return __LINE__; } while (0)
#define PRIMARY 0x83450071u
#define FINAL 0xfedcba72u

static u32 worker(void *arg) {
    u32 value=0,bytes;
    CHECK(ReadFile(GetStdHandle((u32)-10),&value,4,&bytes,0) && bytes==4);
    CHECK(value==0x12345678);
    return FINAL;
}

u32 entry(u64 mode) {
    const u16 *s=GetCommandLineW();
    while (*s) ++s;
    if (s[-1]=='T') {
        handle t=CreateThread(0,0,worker,0,0,0);
        CHECK(t && CloseHandle(t));
        ExitThread(PRIMARY);
    }
    struct security sa={sizeof(sa),0,1};
    handle reader,writer,copy;
    CHECK(CreatePipe(&reader,&writer,&sa,0));
    struct startup si={0};
    si.size=sizeof(si);
    si.flags=0x100;
    si.in=reader;
    struct process pi;
    u16 command[]=L"child.exe T";
    CHECK(CreateProcessW(0,command,0,0,1,0,0,0,&si,&pi));
    CHECK(CloseHandle(reader) && GetThreadId(pi.thread)==pi.tid);
    CHECK(DuplicateHandle(GetCurrentProcess(),pi.thread,GetCurrentProcess(),&copy,0,0,2));
    CHECK(CloseHandle(pi.thread));
    handle objects[2]={pi.process,copy};
    if (mode) CHECK(WaitForMultipleObjects(2,objects,0,3000)==1);
    else CHECK(WaitForSingleObject(copy,3000)==0);
    u32 code;
    CHECK(WaitForMultipleObjects(2,objects,1,0)==258);
    CHECK(GetExitCodeThread(copy,&code) && code==PRIMARY);
    CHECK(WaitForSingleObject(pi.process,0)==258);
    CHECK(GetExitCodeProcess(pi.process,&code) && code==259);
    u32 token=0x12345678,bytes;
    CHECK(WriteFile(writer,&token,4,&bytes,0) && bytes==4 && CloseHandle(writer));
    CHECK(WaitForMultipleObjects(2,objects,1,3000)==0);
    CHECK(GetExitCodeThread(copy,&code) && code==PRIMARY);
    CHECK(GetExitCodeProcess(pi.process,&code) && code==FINAL);
    CHECK(CloseHandle(copy) && CloseHandle(pi.process));
    PRINT("primary and process exited separately\n");
    return 0;
}
