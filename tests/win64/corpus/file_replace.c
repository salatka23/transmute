// Check replace-by-name while an old reader continues using the original object.
typedef unsigned D;
typedef unsigned short W;
typedef unsigned long long U;
typedef void *H;
#define API __declspec(dllimport)
API int ReplaceFileW(const W*,const W*,const W*,D,H,H);
API int ReplaceFileA(const char*,const char*,const char*,D,H,H);
API D GetLastError(void);
API D GetFileAttributesW(const W*);
API int SetFileAttributesW(const W*,D);
API H CreateFileW(const W*,D,D,H,D,D,H);
API int CloseHandle(H);
API int ReadFile(H,H,D,D*,H);
API int GetFileTime(H,U*,U*,U*);
API int SetFileTime(H,const U*,const U*,const U*);
API int GetFileInformationByHandleEx(H,D,H,D);
#define CHECK(condition) do { if (!(condition)) return __LINE__; } while(0)
#define OPEN(path,share) CreateFileW(path,0x80000000,share,0,3,0,0)
#define INVALID ((H)-1)
#define OLD L"original-Ω.bin"
#define NEW L"Incoming\\new-雪.bin"
#define BAK L"Backup\\old.bin"
#define REPLACE ReplaceFileW(OLD,NEW,BAK,0,0,0)
static const U original_created=133485408000000000ULL;
static const U candidate_created=133801632000000000ULL;
static const U candidate_written=133801632120000000ULL;

static int stamp(const W *path,const U *created,const U *written) {
    H f=CreateFileW(path,0x100,7,0,3,0,0);
    return f!=INVALID && SetFileTime(f,created,0,written) && CloseHandle(f);
}
static U identity(H f) {
    U id[3];
    return GetFileInformationByHandleEx(f,18,id,24) ? id[1] : 0;
}
static int content(H f,const char *expected,D length) {
    char text[24];
    D n;
    if (!ReadFile(f,text,sizeof(text),&n,0) || n!=length) return 0;
    for (D i=0;i<n;++i) if(text[i]!=expected[i]) return 0;
    return 1;
}
D entry(void) {
    CHECK(stamp(OLD,&original_created,0) && stamp(NEW,&candidate_created,&candidate_written));
    CHECK(!ReplaceFileW(OLD,NEW,BAK,8,0,0) && GetLastError()==87);
    CHECK(!ReplaceFileW(OLD,NEW,BAK,0,(H)1,0) && GetLastError()==87);
    CHECK(!ReplaceFileW(OLD,L"missing",BAK,0,0,0) && GetLastError()==2);
    CHECK(!ReplaceFileW(OLD,NEW,L"not-found\\bak",0,0,0) && GetLastError()==3);
    CHECK(!ReplaceFileW(OLD,NEW,L"ORIGINAL-Ω.BIN",0,0,0) && GetLastError()==87);
    CHECK(!ReplaceFileW(OLD,NEW,L"junction\\other",0,0,0) && GetLastError()==5);
    CHECK(!ReplaceFileW(OLD,L"bad-link",BAK,0,0,0) && GetLastError()==5);
    H old=OPEN(OLD,1);
    CHECK(old!=INVALID && !REPLACE && GetLastError()==32 && CloseHandle(old));
    H replacement=OPEN(NEW,7);
    U replacement_id=identity(replacement);
    CHECK(replacement_id && !REPLACE && GetLastError()==32 && CloseHandle(replacement));
    CHECK(SetFileAttributesW(BAK,1));
    CHECK(!REPLACE && GetLastError()==5 && SetFileAttributesW(BAK,0x20));
    CHECK(SetFileAttributesW(OLD,1));
    CHECK(!REPLACE && GetLastError()==5 && SetFileAttributesW(OLD,0x20));
    H backup=OPEN(BAK,7);
    CHECK(content(backup,"old-backup",10) && CloseHandle(backup));
    old=OPEN(OLD,7);
    U old_id=identity(old);
    CHECK(old_id && old_id!=replacement_id && REPLACE);
    CHECK(content(old,"original",8) && CloseHandle(old));
    CHECK(GetFileAttributesW(NEW)==~0u && GetLastError()==2);
    H result=OPEN(OLD,7);
    U creation,modified;
    CHECK(identity(result)==replacement_id && GetFileTime(result,&creation,0,&modified));
    CHECK(creation==original_created && modified==candidate_written);
    CHECK(content(result,"replacement",11) && CloseHandle(result));
    backup=OPEN(BAK,7);
    CHECK(identity(backup)==old_id && content(backup,"original",8) && CloseHandle(backup));
    CHECK(ReplaceFileA("single","next",0,6,0,0));
    CHECK(GetFileAttributesW(L"next")==~0u && GetLastError()==2);
    return 0;
}
