#include "api.h"

typedef struct { u64 status, count; } Result;
typedef struct { Result io; u64 position; void *event; } Request;
typedef void (*Apc)(void*,Result*,u32);
typedef void (*Complete)(u32,u32,Request*);
IMPORT u32 NtWriteFile(handle,handle,Apc,void*,Result*,const void*,u32,const long long*,void*);
IMPORT u32 NtReadFile(handle,handle,Apc,void*,Result*,void*,u32,const long long*,void*);
IMPORT int WriteFileEx(handle,const void*,u32,Request*,Complete);
IMPORT int ReadFileEx(handle,void*,u32,Request*,Complete);
IMPORT u32 SleepEx(u32,int);
IMPORT handle CreateIoCompletionPort(handle,handle,u64,u32);
IMPORT int GetQueuedCompletionStatus(handle,u32*,u64*,void**,u32);
IMPORT int CreatePipe(handle*,handle*,void*,u32);

static volatile unsigned trace;
static Request first,second,third;
static handle async;
static char text[16];

static int same(const char *a, const char *b, unsigned n) {
    for (unsigned i=0;i<n;++i) if (a[i]!=b[i]) return 0;
    return 1;
}
static void completed(u32 status,u32 bytes,Request *r) {
    if (status || bytes!=3 || r->io.status || r->io.count!=bytes || r->event!=(void*)17) return;
    if (r==&second) {
        trace=trace*10+2;
        third.event=(void*)17;
        third.position=3;
        if (!ReadFileEx(async,text,3,&third,completed)) trace=99;
    } else if (r==&third && same(text,"XYZ",3)) {
        trace=trace*10+3;
    }
}
static void native_done(void *context, Result *r, u32 reserved) {
    if (context==&first && r==&first.io && !reserved && !r->status && r->count==3)
        trace=trace*10+1;
}
unsigned entry(void) {
    handle sync=CreateFileW(W("C:\\nt-Ω.bin"),0xc0000000,3,0,2,0,0);
    if (sync==(void*)-1) return 1;
    Result io={0};
    long long pos=1,end=-1,current=-2;
    u32 done;
    long long cursor;
    if (NtWriteFile(sync,0,0,0,&io,"abcdef",6,0,0) || io.status || io.count!=6) return 2;
    if (NtReadFile(sync,0,0,0,&io,text,3,&pos,0) || io.count!=3 || !same(text,"bcd",3)) return 3;
    if (!SetFilePointerEx(sync,0,&cursor,1) || cursor!=4) return 4;
    if (NtWriteFile(sync,0,0,0,&io,"E",1,&current,0) || io.count!=1) return 5;
    if (!ReadFile(sync,text,1,&done,0) || done!=1 || text[0]!='f') return 6;
    if (NtReadFile(sync,0,0,0,&io,text,1,0,0)!=0xc0000011 || io.status!=0xc0000011 || io.count) return 7;
    if (!SetFilePointerEx(sync,1,0,0) || NtWriteFile(sync,0,0,0,&io,"++",2,&end,0)) return 8;
    if (!SetFilePointerEx(sync,0,&cursor,1) || cursor!=8) return 9;
    SetLastError(717);
    if (NtReadFile((void*)0x1234,0,0,0,&io,text,1,0,0)!=0xc0000008 || GetLastError()!=717) return 10;
    if (NtReadFile(sync,0,0,0,&io,(void*)1,4,&pos,0)!=0xc0000005 || GetLastError()!=717) return 11;
    if (!SetFilePointerEx(sync,0,&cursor,1) || cursor!=8) return 12;
    if (!CloseHandle(sync)) return 13;

    async=CreateFileW(W("C:\\nt-Ω.bin"),0xc0000000,3,0,3,0x40000000,0);
    handle ready=CreateEventW(0,0,0,0);
    if (async==(void*)-1 || !ready || NtReadFile(async,0,0,0,&io,text,1,0,0)!=0xc000000d) return 14;
    pos=0;
    if (NtReadFile(async,ready,native_done,&first,&first.io,text,3,&pos,0) ||
        WaitForSingleObject(ready,0)!=0 || !same(text,"abc",3)) return 15;
    if (trace || SleepEx(0,0) || trace || SleepEx(10,1)!=0xc0 || trace!=1) return 16;
    second.event=(void*)17;
    second.position=3;
    if (!WriteFileEx(async,"XYZ",3,&second,completed) || trace!=1) return 17;
    if (SleepEx(10,1)!=0xc0 || trace!=123) return 18;
    handle port=CreateIoCompletionPort(async,0,0x1234567887654321ULL,1);
    if (!port) return 19;
    if (NtReadFile(async,0,0,&first,&io,text,8,&pos,0) || !same(text,"abcXYZ++",8)) return 20;
    u64 key=0;
    void *request=0;
    if (!GetQueuedCompletionStatus(port,&done,&key,&request,0) || done!=8 ||
        key!=0x1234567887654321ULL || request!=&first) return 21;
    if (ReadFileEx(async,text,3,&first,completed) || GetLastError()!=87) return 22;
    if (!CloseHandle(ready) || !CloseHandle(async) || !CloseHandle(port)) return 23;

    handle reader,writer;
    if (!CreatePipe(&reader,&writer,0,0)) return 24;
    if (NtWriteFile(writer,0,0,0,&io,"pipe",4,0,0) || io.count!=4) return 25;
    if (NtReadFile(reader,0,0,0,&io,text,8,0,0) || io.count!=4 || !same(text,"pipe",4)) return 26;
    if (!CloseHandle(writer) || !CloseHandle(reader)) return 27;
    static const char message[]="NT I/O, offsets, APCs, ports and pipes OK\n";
    if (NtWriteFile(GetStdHandle((u32)-11),0,0,0,&io,message,sizeof(message)-1,0,0) ||
        io.count!=sizeof(message)-1) return 28;
    return 0;
}
