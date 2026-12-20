// Independent x64 client for rename, deferred deletion and POSIX close timing.
typedef unsigned D;
typedef unsigned char B;
typedef unsigned short W;
typedef unsigned long long U;
typedef void *H;
#define API __declspec(dllimport)
API H CreateFileW(const W*,D,D,H,D,D,H);
API int CreateDirectoryW(const W*,H);
API int GetFileInformationByHandleEx(H,D,H,D);
API int SetFileInformationByHandle(H,D,H,D);
API int CloseHandle(H);
API int ReadFile(H,H,D,D*,H);
API int WriteFile(H,const void*,D,D*,H);
API D GetLastError(void);
#define CHECK(expr) do { if (!(expr)) return __LINE__; } while (0)
#define INVALID ((H)-1)
#define RW 0xc0000000u
#define DELETE 0x10000u
#define OPEN(path,access,mode) CreateFileW(path,access,7,0,mode,0,0)
#define GET GetFileInformationByHandleEx
#define SET SetFileInformationByHandle
struct rename { D flags,pad; H root; D bytes; W name[80]; };
_Static_assert(__builtin_offsetof(struct rename,name)==20,"Win64 FILE_RENAME_INFO");
static int move(H f,D kind,H root,const W *name,D flags) {
    struct rename r;
    r.flags=flags;
    r.root=root;
    D n=0;
    while (name[n]) { r.name[n]=name[n]; ++n; }
    r.bytes=2*n;
    return SET(f,kind,&r,20+r.bytes);
}
D entry(void) {
    D n;
    U id[3],again[3];
    B info[24];
    CHECK(CreateDirectoryW(L"dest",0));
    H dir=CreateFileW(L"dest",DELETE|1,7,0,3,0x02000000,0);
    H source=CreateFileW(L"original.tmp",DELETE|RW,0,0,1,0,0);
    CHECK(dir!=INVALID && source!=INVALID);
    CHECK(WriteFile(source,"source",6,&n,0) && n==6 && GET(source,18,id,24));
    CHECK(move(source,3,dir,L"named-Ω",0) && GET(source,18,again,24) && again[1]==id[1]);
    CHECK(OPEN(L"original.tmp",0,3)==INVALID && GetLastError()==2);
    H target=CreateFileW(L"old",RW,0,0,1,0,0);
    CHECK(target!=INVALID && WriteFile(target,"prior",5,&n,0));
    CHECK(!move(source,3,0,L"C:\\old",0) && GetLastError()==183);
    CHECK(!move(source,3,0,L"C:\\old",1) && GetLastError()==32);
    CHECK(move(source,22,0,L"C:\\old",3));
    CHECK(GET(target,18,again,24) && again[1]!=id[1] && CloseHandle(target));
    CHECK(move(source,3,dir,L"result-雪.bin",0) && CloseHandle(source));
    CHECK(OPEN(L"old",0,3)==INVALID && GetLastError()==2);
    B yes=1,no=0;
    CHECK(!SET(dir,4,&yes,1) && GetLastError()==145);
    CHECK(CloseHandle(dir));
    H f=OPEN(L"dest\\result-雪.bin",RW,3);
    CHECK(f!=INVALID && GET(f,18,again,24) && again[1]==id[1]);
    CHECK(!SET(f,4,&yes,1) && GetLastError()==5);
    CHECK(!move(f,3,0,L"denied",0) && GetLastError()==5 && CloseHandle(f));

    f=OPEN(L"gone",DELETE|RW,1);
    H extra=OPEN(L"gone",0x80000000u,3);
    CHECK(f!=INVALID && extra!=INVALID && SET(f,4,&yes,1));
    CHECK(GET(extra,1,info,24) && info[20] && !info[21]);
    CHECK(OPEN(L"gone",0,3)==INVALID && GetLastError()==5);
    CHECK(SET(f,4,&no,1) && GET(extra,1,info,24) && !info[20]);
    H reopened=OPEN(L"gone",0,3);
    CHECK(reopened!=INVALID && CloseHandle(reopened));
    CHECK(SET(f,4,&yes,1) && CloseHandle(f));
    CHECK(OPEN(L"gone",0,3)==INVALID && GetLastError()==5);
    CHECK(CloseHandle(extra) && OPEN(L"gone",0,3)==INVALID && GetLastError()==2);

    f=OPEN(L"again",DELETE|RW,1);
    extra=OPEN(L"again",0x80000000u,3);
    CHECK(f!=INVALID && extra!=INVALID && WriteFile(f,"ABC",3,&n,0));
    D flags=3; // DELETE | POSIX_SEMANTICS
    CHECK(SET(f,21,&flags,4) && CloseHandle(f));
    reopened=OPEN(L"again",RW,1);
    CHECK(reopened!=INVALID && WriteFile(reopened,"new",3,&n,0) && CloseHandle(reopened));
    CHECK(ReadFile(extra,info,3,&n,0) && n==3 && info[0]=='A' && info[1]=='B' && info[2]=='C');
    CHECK(CloseHandle(extra));
    f=CreateFileW(L"scratch",RW,7,0,1,0x04000000,0);
    CHECK(f!=INVALID && CloseHandle(f) && OPEN(L"scratch",0,3)==INVALID && GetLastError()==2);
    CHECK(CreateDirectoryW(L"empty",0));
    dir=CreateFileW(L"empty",DELETE,7,0,3,0x02000000,0);
    CHECK(dir!=INVALID && SET(dir,4,&yes,1) && CloseHandle(dir));
    return 0;
}
