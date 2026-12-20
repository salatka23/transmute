// A nine-argument native-to-guest progress callback re-enters the same file API.
typedef void *H;
typedef unsigned D;
typedef unsigned short W;
typedef unsigned long long U;
typedef D (*Progress)(U,U,U,U,D,D,H,H,H);
#define API __declspec(dllimport)
API int CopyFileExW(const W*,const W*,Progress,H,volatile int*,D);
API int CopyFileExA(const char*,const char*,Progress,H,volatile int*,D);
API int GetFileSizeEx(H,U*);
API D GetFileAttributesW(const W*);
API int SetFileAttributesW(const W*,D);
API D GetLastError(void);
API int SetFilePointerEx(H,long long,U*,D);
API int ReadFile(H,H,D,D*,H);
API int SetCurrentDirectoryW(const W*);
API int SetHandleInformation(H,D,D);
#define CHECK(condition) do { if (!(condition)) return __LINE__; } while(0)
#define SOURCE L"C:\\input-雪.bin"
#define SIZE 196745
#define ABORTED 1235
#define FAIL_IF_EXISTS 1
#define RESTART 2
#define QUIET 3
#define FLAG_CANCEL 4
#define RESUME 5
#define NESTED 6
#define PROTECT 7
static volatile int cancel;
static volatile D failure, nested_calls;
static H borrowed_source,borrowed_destination;
typedef struct { D mode,calls; U previous; } ProgressState;
static D inner(U total,U done,U stream,U progress,D index,D why,H source,H dest,H data) {
    U n;
    if (total!=6 || stream!=6 || done!=progress || index!=1 || why!=(nested_calls==0) ||
        data!=(H)0x111122223333ULL || !GetFileSizeEx(source,&n) || n!=6 || !GetFileSizeEx(dest,&n))
        failure=__LINE__;
    ++nested_calls;
    return 0;
}
static D progress(U total,U bytes,U stream,U copied,D index,D why,H source,H dest,H data) {
    ProgressState *s=(ProgressState*)data;
    U n;
    D got;
    unsigned char first;
    if (!s || total!=SIZE || total!=stream || bytes!=copied || copied>SIZE || index!=1 ||
        why!=(s->calls==0) || !source || !dest || source==dest || !GetFileSizeEx(source,&n) || n!=SIZE ||
        !GetFileSizeEx(dest,&n) || n<bytes || (!s->calls && bytes!=s->previous) ||
        (s->calls && bytes<=s->previous)) {
        failure=__LINE__;
        return 1;
    }
    if (!s->calls) { borrowed_source=source; borrowed_destination=dest; }
    else if (borrowed_source!=source || borrowed_destination!=dest) failure=__LINE__;
    // Guest seeks on the borrowed handles cannot redirect the transfer.
    if (!SetFilePointerEx(source,0,0,0) || !ReadFile(source,&first,1,&got,0) || got!=1 || first!=19 ||
        !SetFilePointerEx(dest,0,0,0)) failure=__LINE__;
    if (s->mode==NESTED && !s->calls) {
        if (!CopyFileExA("small.txt","side.txt",inner,(H)0x111122223333ULL,0,FAIL_IF_EXISTS) ||
            nested_calls<2) failure=__LINE__;
    }
    if (s->mode==PROTECT && !s->calls && !SetHandleInformation(source,2,2)) failure=__LINE__;
    ++s->calls;
    s->previous=bytes;
    if (s->mode==QUIET) return 3;
    if (s->mode==FLAG_CANCEL && bytes) cancel=1;
    if (bytes && s->mode==1 && !SetCurrentDirectoryW(L"C:\\moved")) failure=__LINE__;
    return bytes && s->mode<=2 ? s->mode : 0;
}
D entry(void) {
    U size;
    ProgressState s={NESTED,0,0};
    CHECK(CopyFileExW(SOURCE,L"complete.bin",progress,&s,&cancel,FAIL_IF_EXISTS));
    CHECK(!failure && nested_calls>=2 && s.calls>2 && s.previous==SIZE);
    CHECK(!GetFileSizeEx(borrowed_source,&size) && GetLastError()==6);
    CHECK(!GetFileSizeEx(borrowed_destination,&size) && GetLastError()==6);
    CHECK(!CopyFileExW(SOURCE,L"complete.bin",0,0,0,FAIL_IF_EXISTS) && GetLastError()==80);
    s=(ProgressState){1,0,0};
    CHECK(!CopyFileExW(SOURCE,L"cancel.bin",progress,&s,0,0) && GetLastError()==ABORTED);
    CHECK(!failure && s.calls==2 && s.previous>0 && s.previous<SIZE);
    CHECK(GetFileAttributesW(L"C:\\cancel.bin")==~0u && GetLastError()==2);
    CHECK(SetCurrentDirectoryW(L"C:\\"));
    s=(ProgressState){2,0,0};
    CHECK(!CopyFileExW(SOURCE,L"resume.bin",progress,&s,0,RESTART) && GetLastError()==ABORTED);
    CHECK(!failure && s.calls==2 && s.previous<SIZE && GetFileAttributesW(L"resume.bin")!=~0u);
    s.mode=RESUME; s.calls=0;
    CHECK(CopyFileExW(SOURCE,L"resume.bin",progress,&s,0,RESTART));
    CHECK(!failure && s.calls>=2 && s.previous==SIZE);
    s=(ProgressState){QUIET,0,0};
    CHECK(CopyFileExW(SOURCE,L"quiet.bin",progress,&s,0,0x1000));
    CHECK(!failure && s.calls==1);
    s=(ProgressState){FLAG_CANCEL,0,0};
    CHECK(!CopyFileExW(SOURCE,L"flag.bin",progress,&s,&cancel,0) && GetLastError()==ABORTED);
    CHECK(!failure && s.calls==2 && cancel);
    CHECK(!CopyFileExW(SOURCE,L"guard.bin",0,0,&cancel,0) && GetLastError()==ABORTED);
    cancel=0;
    CHECK(!CopyFileExW(SOURCE,L"invalid.bin",0,0,(void*)1,0) && GetLastError()==998);
    CHECK(!CopyFileExW(SOURCE,L"invalid.bin",0,0,0,0x80000000u) && GetLastError()==87);
    CHECK(!CopyFileExW(L"missing",L"invalid.bin",0,0,0,0) && GetLastError()==2);
    CHECK(SetFileAttributesW(L"guard.bin",2));
    CHECK(!CopyFileExW(SOURCE,L"guard.bin",0,0,0,0) && GetLastError()==5);
    CHECK(SetFileAttributesW(L"guard.bin",1));
    CHECK(!CopyFileExW(SOURCE,L"guard.bin",0,0,0,0) && GetLastError()==5);
    CHECK(!CopyFileExW(L"guard.bin",L"invalid.bin",0,0,0,4) && GetLastError()==5);
    s=(ProgressState){PROTECT,0,0};
    CHECK(CopyFileExW(SOURCE,L"protected.bin",progress,&s,0,0) && !failure);
    CHECK(!GetFileSizeEx(borrowed_source,&size) && GetLastError()==6);
    return 0;
}
