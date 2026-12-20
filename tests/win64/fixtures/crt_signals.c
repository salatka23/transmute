#include "api.h"

typedef void (*Action)(int);
typedef Action (*Install)(int,Action);
typedef int (*Send)(int);
typedef void (*Abort)(void);
typedef int* (*Errno)(void);
typedef int (*Filter)(u32,void*);
static Install install;
static Send send;
static Abort crash;
static u32 calls,failures;
static void** (*pointers)(void);
static int* (*fpecode)(void);
static void* expected_info;
static int expected_fp;
#define IGN ((Action)1)
#define ERR ((Action)~0ULL)
#define CHECK(t) do { if (!(t)) return __LINE__; } while (0)

static void nested(int code) {
    if (code!=15 || install(15,IGN)!=0) ++failures;
    calls=calls*10+2;
}
static void on_int(int code) {
    if (code!=2 || install(2,IGN)!=0) ++failures;
    calls=calls*10+1;
    if (send(15)!=0 || send(2)!=0) ++failures;
    calls=calls*10+3;
}
static void fault(int code) {
    if (code!=11 || install(11,IGN)!=0 || *pointers()!=expected_info) ++failures;
    calls=calls*10+4;
}
static void fp(int code,int subcode) {
    if (code!=8 || subcode!=expected_fp || *fpecode()!=subcode || *pointers()!=expected_info)
        ++failures;
    calls=calls*10+5;
}
static void on_abort(int code) {
    if (code==22) PRINT("abort callback\n");
}
static u32 child(void* p) {
    if (p) { send(15); return 91; }
    // SIGSEGV has per-thread disposition. SIGINT is shared by the process.
    if (install(11,IGN)!=0 || send(11)!=0) return 50;
    if (install(2,IGN)!=on_int) return 51;
    if (send(2)!=0) return 52;
    return 17;
}

int entry(u64 mode) {
    handle crt=LoadLibraryW(W("msvcr120.dll"));
    install=(Install)GetProcAddress(crt,"signal");
    send=(Send)GetProcAddress(crt,"raise");
    crash=(Abort)GetProcAddress(crt,"abort");
    Errno error=(Errno)GetProcAddress(crt,"_errno");
    Filter filter=(Filter)GetProcAddress(crt,"_XcptFilter");
    pointers=(void** (*)(void))GetProcAddress(crt,"__pxcptinfoptrs");
    fpecode=(int* (*)(void))GetProcAddress(crt,"__fpecode");
    CHECK(install && send && crash && error && filter && pointers && fpecode);
    if (mode==1) { send(15); return 92; }
    if (mode==2) { install(22,on_abort); crash(); return 93; }
    if (mode==3) { install(22,IGN); crash(); return 94; }
    if (mode==4) {
        handle thread=CreateThread(0,0,child,(void*)1,0,0);
        if (thread) WaitForSingleObject(thread,5000);
        return 95;
    }
    int* err=error();
    CHECK(install(99,IGN)==ERR && *err==22);
    *err=0;
    CHECK(send(0)!=0 && *err==22);
    *err=18;
    CHECK(install(2,IGN)==0 && install(2,on_int)==IGN && install(15,nested)==0);
    CHECK(send(2)==0 && calls==123 && failures==0 && *err==18);
    CHECK(install(2,on_int)==IGN && install(15,0)==IGN);
    CHECK(install(11,fault)==0);
    handle thread=CreateThread(0,0,child,0,0,0);
    u32 result=0;
    CHECK(thread && !WaitForSingleObject(thread,5000) && GetExitCodeThread(thread,&result));
    CHECK(CloseHandle(thread) && result==17 && install(2,0)==IGN && calls==123);
    CHECK(send(11)==0 && calls==1234 && !failures && install(11,0)==IGN);
    CHECK(install(6,IGN)==0 && send(22)==0 && install(22,0)==IGN);
    static u64 record[20],context[160];
    void* info[2]={record,context};
    expected_info=info;
    record[0]=0xc0000005;
    CHECK(filter(0xc0000005,info)==0);
    CHECK(install(11,fault)==0);
    CHECK(filter(0xe0434352,info)==0 && filter(0xc0000005,info)==-1 && calls==12344);
    CHECK(!failures && filter(0xc0000005,info)==-1 && calls==12344);
    CHECK(install(4,IGN)==0 && filter(0xc000001d,info)==-1 && filter(0xc0000096,info)==-1);
    CHECK(filter(0xc0000094,info)==0 && !*pointers());
    *fpecode()=73;
    expected_fp=0x83;
    CHECK(install(8,(Action)fp)==0 && filter(0xc000008e,info)==-1 && calls==123445);
    CHECK(!*pointers() && *fpecode()==73 && !failures);
    expected_info=0; expected_fp=0x8c;
    CHECK(!send(8) && !send(8) && calls==12344555 && !failures && *fpecode()==73);
    return PRINT("Guest CRT signals, reentry and exception filter OK\n") ? 0 : 99;
}
