// Unwind through two active native file transfers and verify borrowed tokens
// and both partial destinations were retired before resuming the guest.
typedef void *H;
typedef unsigned D;
typedef unsigned short W;
typedef unsigned long long U;
typedef D (*Progress)(U,U,U,U,D,D,H,H,H);
#define API __declspec(dllimport)
API int CopyFileExW(const W*,const W*,Progress,H,volatile int*,D);
API int GetFileSizeEx(H,U*);
API D GetLastError(void);
API D GetFileAttributesW(const W*);
API void RaiseException(D,D,D,const U*);
API void ExitProcess(D);
API W *GetCommandLineW(void);

static H volatile handles[4];
static volatile D trace;
static volatile int stop;
static D inner(U total,U done,U stream,U progress,D index,D why,H source,H dest,H data) {
    if (why) { handles[2]=source; handles[3]=dest; return 0; }
    if (!done || index!=1 || !progress || total!=stream || data!=(H)2) return 1;
    trace=2;
    if (stop) ExitProcess(61);
    RaiseException(0xe0050001,0,0,0);
    trace=9;
    return 1;
}
static D outer(U total,U done,U stream,U progress,D index,D why,H source,H dest,H data) {
    if (why) { handles[0]=source; handles[1]=dest; return 0; }
    if (!done || index!=1 || !progress || total!=stream || data!=(H)1) return 1;
    trace=1;
    CopyFileExW(L"source",L"nested",inner,(H)2,0,0);
    trace=8;
    return 1;
}
D entry(void) {
    for (const W *arg=GetCommandLineW();*arg;++arg)
        if (arg[0]=='#' && arg[1]=='x') stop=1;
    __try { CopyFileExW(L"source",L"outer",outer,(H)1,0,0); return 81; }
    __except (1) {
        if (trace!=2 || stop) return 82;
        for (D i=0;i<4;i++) {
            U size;
            if (!handles[i] || GetFileSizeEx(handles[i],&size) || GetLastError()!=6) return 83;
        }
        if (GetFileAttributesW(L"outer")!=~0u || GetFileAttributesW(L"nested")!=~0u) return 84;
    }
    return CopyFileExW(L"source",L"after",0,0,0,1) ? 0 : 85;
}
