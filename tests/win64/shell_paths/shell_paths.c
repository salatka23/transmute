#include "api.h"

IMPORT u32 SHGetKnownFolderPath(const void*,u32,handle,u16**);
IMPORT u32 SHGetFolderPathA(handle,int,handle,u32,char*);
IMPORT u32 SHGetFolderPathW(handle,int,handle,u32,u16*);
IMPORT u32 SHGetSpecialFolderLocation(handle,int,void**);
IMPORT int SHGetPathFromIDListA(const void*,char*);
IMPORT int SHGetPathFromIDListW(const void*,u16*);
IMPORT void CoTaskMemFree(void*);
IMPORT void* CoTaskMemRealloc(void*,u64);

#define PATH_API(S,T) \
    IMPORT int PathRemoveFileSpec##S(T*); \
    IMPORT T* PathCombine##S(T*,const T*,const T*); \
    IMPORT int PathAppend##S(T*,const T*); \
    IMPORT int PathIsRelative##S(const T*); \
    IMPORT int PathCanonicalize##S(T*,const T*); \
    IMPORT T* PathFindExtension##S(const T*); \
    IMPORT T* PathFindFileName##S(const T*); \
    IMPORT void PathRemoveExtension##S(T*); \
    IMPORT int PathGetDriveNumber##S(const T*); \
    IMPORT void PathStripPath##S(T*); \
    IMPORT int PathIsNetworkPath##S(const T*); \
    IMPORT int PathFileExists##S(const T*); \
    IMPORT int PathIsDirectory##S(const T*); \
    IMPORT int PathMatchSpec##S(const T*,const T*); \
    IMPORT u32 PathMatchSpecEx##S(const T*,const T*,u32); \
    IMPORT int PathCompactPathEx##S(T*,const T*,u32,u32); \
    IMPORT u32 PathCreateFromUrl##S(const T*,T*,u32*,u32)

PATH_API(A,char);
PATH_API(W,u16);

#define CHECK(expr) do { if (!(expr)) return __LINE__; } while (0)
#define NUMBER(expr) CHECK(number((u32)(expr)))
#define ANSI(text) CHECK(ansi(text))
#define WIDE(text) CHECK(wide(text))

// Stream the actual DWORDs and NUL-terminated buffers to the independent
// oracle. Nested failures preserve their source line in the guest exit code.
static int number(u32 value) { return print_text((const char*)&value,4); }
static int ansi(const char* text) {
    for (u32 n=0;n<260;++n) if (!text[n]) return print_text(text,n+1);
    return 0;
}
static int wide(const u16* text) {
    for (u32 n=0;n<260;++n) if (!text[n]) return print_text((const char*)text,2*(n+1));
    return 0;
}

static char a[261];
static u16 w[261];
typedef int (*Token)(handle,u32,handle*);
typedef struct { const handle* methods; } Allocator;
typedef u32 (*GetAllocator)(u32,Allocator**);
typedef int (*DidAlloc)(Allocator*,const void*);
typedef u32 (*Release)(Allocator*);
static Allocator* allocator;
static int owned(const void* ptr) {
    return ((DidAlloc)allocator->methods[7])(allocator,ptr)==1;
}

static int absent(handle dll,const char* symbol) {
    SetLastError(0);
    return !GetProcAddress(dll,symbol) && GetLastError()==127;
}

static int ownership(void) {
    handle shell=GetModuleHandleW(W("shell32")), paths=GetModuleHandleW(W("shlwapi"));
    handle kernel=GetModuleHandleW(W("kernel32")), legacy=LoadLibraryW(W("shfolder"));
    CHECK(shell && paths && kernel && legacy && shell!=paths);
    CHECK(GetProcAddress(shell,"SHGetKnownFolderPath") && absent(shell,"SHGetKnownFolderPathW"));
    CHECK(absent(paths,"SHGetKnownFolderPath") && absent(kernel,"SHGetKnownFolderPath"));
    CHECK(GetProcAddress(legacy,"SHGetFolderPathA") && absent(legacy,"SHGetKnownFolderPath"));
    static const char* const names[]={
        "PathFindFileNameA","PathFileExistsW","PathMatchSpecA","PathMatchSpecExW",
        "PathCompactPathExA","PathCreateFromUrlW"
    };
    for (u32 i=0;i<sizeof(names)/sizeof(*names);++i) {
        CHECK(GetProcAddress(paths,names[i]));
        CHECK(absent(shell,names[i]) && absent(kernel,names[i]));
    }
    CHECK(absent(paths,"PathMatchSpec") && absent(paths,"PathCreateFromURLA"));
    CHECK(FreeLibrary(legacy));
    GetAllocator get=(GetAllocator)GetProcAddress(GetModuleHandleW(W("ole32")),"CoGetMalloc");
    CHECK(get && !get(1,&allocator) && allocator);
    return 0;
}

static int release(void* ptr) {
    if (!ptr || !owned(ptr)) return 0;
    CoTaskMemFree(ptr);
    return !owned(ptr);
}

static int folder_matrix(void) {
    // The guest input contains only little-endian IDs and optional CSIDLs.
    // No directory names or expected HRESULTs are present in this file.
    handle in=CreateFileW(W("C:\\folder-ids.bin"),0x80000000u,1,0,3,0,0);
    CHECK(in && in!=(handle)-1);
    for (;;) {
        struct { u8 guid[16]; u32 csidl; } row;
        u32 n=0;
        CHECK(ReadFile(in,&row,sizeof(row),&n,0));
        if (!n) break;
        CHECK(n==sizeof(row));
        u16* path=(u16*)1;
        u32 status=SHGetKnownFolderPath(row.guid,0x4000,0,&path);
        NUMBER(status);
        if (!status) {
            CHECK(path && path!=(u16*)1);
            WIDE(path);
            CHECK(release(path));
        } else CHECK(!path);
        if (row.csidl!=0xffffffffu) {
            CHECK(!SHGetFolderPathA(0,row.csidl|0x4000,0,0,a));
            CHECK(!SHGetFolderPathW(0,row.csidl|0x4000,0,1,w));
            ANSI(a);
            WIDE(w);
        }
    }
    CHECK(CloseHandle(in));
    CHECK(!PathFileExistsW(W("C:\\Users")) && !PathFileExistsA("C:\\Windows"));
    return 0;
}

// FOLDERID_Downloads and FOLDERID_Pictures, in Win64 memory order.
static const u8 downloads[]={0x90,0xe2,0x4d,0x37,0x3f,0x12,0x65,0x45,0x91,0x64,0x39,0xc4,0x92,0x5e,0x46,0x7b};
static const u8 pictures[]={0x30,0x81,0xe2,0x33,0x1e,0x4e,0x76,0x46,0x83,0x5a,0x98,0x39,0x5c,0x3b,0xc3,0xbb};

static int folder_error(const void* id,u32 flags,handle token) {
    u16* path=(u16*)1;
    u32 status=SHGetKnownFolderPath(id,flags,token,&path);
    return status && !path && number(status);
}

static int folder_lifetime(void) {
    CHECK(folder_error(downloads,0,0)); // missing parent
    CHECK(folder_error(0,0,0));
    CHECK(folder_error((const void*)1,0,0));
    CHECK(folder_error(downloads,1,0));
    CHECK(folder_error(downloads,0x4200,0)); // NOT_PARENT_RELATIVE requires DEFAULT_PATH
    CHECK(folder_error(downloads,0x4800,0)); // INIT requires CREATE
    NUMBER(SHGetKnownFolderPath(downloads,0x4000,0,0));
    NUMBER(SHGetKnownFolderPath(downloads,0x4000,0,(u16**)1));

    u16 *first=0,*second=0;
    CHECK(!SHGetKnownFolderPath(downloads,0x4600,0,&first) && first);
    CHECK(!PathFileExistsW(first));
    CHECK(!SHGetKnownFolderPath(downloads,0x8000,0,&second) && second && first!=second);
    CHECK(PathIsDirectoryW(second)==0x10 && owned(first) && owned(second));
    first[0]='!';
    CHECK(second[0]=='C' && release(first));
    second=(u16*)CoTaskMemRealloc(second,1024);
    CHECK(second && owned(second));
    WIDE(second);
    CHECK(release(second));
    CoTaskMemFree(0);
    CHECK(!SHGetKnownFolderPath(downloads,0,0,&second) && second);
    WIDE(second);
    CHECK(release(second));
    CHECK(!SHGetKnownFolderPath(downloads,0x4000,(handle)-1,&second) && second);
    WIDE(second);
    CHECK(release(second));
    CHECK(!SHGetFolderPathW(0,0x4005,(handle)-1,0,w));
    WIDE(w);

    handle advapi=LoadLibraryW(W("advapi32")), token=0;
    CHECK(advapi);
    Token open_token=(Token)GetProcAddress(advapi,"OpenProcessToken");
    CHECK(open_token && open_token(GetCurrentProcess(),0x0c,&token));
    CHECK(!SHGetKnownFolderPath(downloads,0,token,&second) && second);
    WIDE(second);
    CHECK(release(second) && CloseHandle(token));
    CHECK(folder_error(downloads,0x4000,token));
    CHECK(open_token(GetCurrentProcess(),0,&token));
    CHECK(folder_error(downloads,0x4000,token));
    CHECK(CloseHandle(token) && FreeLibrary(advapi));

    // Legacy PIDLs and GUID queries share a root, including recursive creation.
    void* item=0;
    CHECK(!SHGetSpecialFolderLocation(0,0x8007,&item) && item);
    CHECK(SHGetPathFromIDListA(item,a) && SHGetPathFromIDListW(item,w));
    CHECK(PathIsDirectoryA(a)==0x10 && PathIsDirectoryW(w)==0x10);
    ANSI(a);
    WIDE(w);
    CHECK(release(item));
    CHECK(!SHGetKnownFolderPath(pictures,0xc000,0,&second) && second);
    CHECK(PathIsDirectoryW(second)==0x10 && release(second));
    handle file=CreateFileW(W("C:\\Users\\Transmute\\Pictures\\Screenshots"),0x40000000u,0,0,1,0,0);
    CHECK(file && file!=(handle)-1 && CloseHandle(file));
    static const u8 screenshots[]={0x81,0xde,0xbe,0xb7,0x94,0xdf,0x82,0x46,0xa7,0xd8,0x57,0xa5,0x26,0x20,0xb8,0x6f};
    CHECK(folder_error(screenshots,0,0));
    CHECK(folder_error(screenshots,0x8000,0));
    return 0;
}

static int lexical(void) {
    CHECK(PathCombineA(a,"C:\\base","資料\\café.δ")==a);
    ANSI(a);
    NUMBER(PathFindFileNameA(a)-a);
    NUMBER(PathFindExtensionA(a)-a);
    PathRemoveExtensionA(a);
    ANSI(a);
    NUMBER(PathFindExtensionA(a)-a);
    PathStripPathA(a);
    ANSI(a);
    CHECK(PathCombineW(w,W("C:\\🌱\\dir"),W("résumé.exe"))==w);
    WIDE(w);
    NUMBER(PathFindFileNameW(w)-w);
    NUMBER(PathFindExtensionW(w)-w);
    PathRemoveExtensionW(w);
    PathStripPathW(w);
    WIDE(w);
    CHECK(PathCanonicalizeA(a,"C:\\one\\..\\two\\.\\file.txt"));
    CHECK(PathAppendA(a,"\\..\\leaf.txt"));
    ANSI(a);
    CHECK(PathRemoveFileSpecA(a));
    ANSI(a);
    CHECK(PathCanonicalizeW(w,W("C:\\..\\..\\a\\.\\b\\..\\")));
    WIDE(w);
    CHECK(PathAppendW(w,W("\\nested")));
    CHECK(PathCombineW(w,w,W("..\\child"))==w);
    WIDE(w);
    CHECK(PathCombineW(w,W("\\\\server\\share\\sub"),W("\\new"))==w);
    WIDE(w);
    CHECK(PathRemoveFileSpecW(w) && !PathRemoveFileSpecW(w));
    WIDE(w);
    CHECK(PathCombineA(a,"D:\\trailing\\",0)==a);
    ANSI(a);
    CHECK(PathCombineA(a,0,"e:relative")==a);
    ANSI(a);
    static char dots[260]="..\\first\\next";
    CHECK(PathAppendA(dots,"last"));
    ANSI(dots);
    NUMBER(PathIsRelativeA("plain"));
    NUMBER(PathIsRelativeW(W("\\root")));
    NUMBER(PathGetDriveNumberA("z:\\dir"));
    NUMBER(PathGetDriveNumberW(W("no-drive")));
    NUMBER(PathIsNetworkPathA("\\\\machine\\share"));
    NUMBER(PathIsNetworkPathW(W("C:\\local")));
    NUMBER(PathIsDirectoryA("c:\\資料"));
    NUMBER(PathIsDirectoryW(W("C:\\資料\\CAFÉ.txt")));
    NUMBER(PathFileExistsA("C:\\資料\\café.txt"));
    NUMBER(PathFileExistsW(W("C:\\資料\\CAFÉ.txt")));
    CHECK(!PathFileExistsA("C:\\missing"));
    NUMBER(GetLastError());
    CHECK(!PathFileExistsW(W("C:\\missing")));
    NUMBER(GetLastError());
    CHECK(!PathFileExistsW(W("\\\\machine\\share\\thing")) && !PathFileExistsA("C:\\escape\\file"));
    CHECK(!PathIsDirectoryW(W("C:\\escape")) && !PathIsDirectoryA("D:\\"));
    CHECK(!PathCanonicalizeA(a,0) && !PathCanonicalizeW(0,W("x")));
    CHECK(!PathCombineA(a,0,0) && !PathAppendW(w,0));
    CHECK(!PathFindExtensionA("\xc3\x28"));
    NUMBER(GetLastError());

    // Capacity is MAX_PATH including NUL, in the destination's encoding.
    for (u32 i=0;i<258;i+=2) { a[i]=(char)0xc3; a[i+1]=(char)0xa9; }
    a[258]=0; a[259]='!'; a[260]='!';
    CHECK(!PathAppendA(a,"x"));
    NUMBER(GetLastError());
    CHECK(!a[258] && a[259]=='!' && a[260]=='!');
    for (u32 i=0;i<259;++i) w[i]='w';
    w[259]=0; w[260]='!';
    CHECK(!PathCombineW(w,w,W("x")));
    NUMBER(GetLastError());
    CHECK(!w[259] && w[260]=='!');
    return 0;
}

static int matching(void) {
    NUMBER(PathMatchSpecA("Report.TXT","*.cpp;   *.txt"));
    NUMBER(PathMatchSpecW(W("資料\\Report.Doc"),W("*.xml;*.doc")));
    NUMBER(PathMatchSpecW(W("README"),W("*.*")));
    NUMBER(PathMatchSpecA("abdcabcd","a*b?d"));
    NUMBER(PathMatchSpecA("aXXb","a?b"));
    NUMBER(PathMatchSpecA("é.txt","?.TXT"));
    NUMBER(PathMatchSpecW(W("CAFÉ.txt"),W("café.TXT")));
    NUMBER(PathMatchSpecW(W("x[7]"),W("x[7]")));
    NUMBER(PathMatchSpecExA("name.txt","*.xml;*.txt",0));
    NUMBER(PathMatchSpecExW(W("name.txt"),W("*.xml;   *.txt"),1));
    NUMBER(PathMatchSpecExA("a;b","a;b",0));
    NUMBER(PathMatchSpecExA("report.txt","   report.t?t",0));
    NUMBER(PathMatchSpecExW(W("report.txt"),W("   report.t?t"),0x10000));
    NUMBER(PathMatchSpecExA("report.txt","*.csv;   report.t?t",0x10001));
    NUMBER(PathMatchSpecExW(W(" leading"),W("no; leading"),0x10001));
    NUMBER(PathMatchSpecExA("a","*",2));
    NUMBER(PathMatchSpecExW(W("x"),0,0));
    NUMBER(PathMatchSpecExA("\xc3\x28","*",0));
    NUMBER(PathMatchSpecW(0,W("*")));
    return 0;
}

static int compacting(void) {
    a[10]='!';
    CHECK(PathCompactPathExA(a,"My Filename",10,0) && a[10]=='!');
    ANSI(a);
    CHECK(PathCompactPathExW(w,W("D:/Directory/Sub/File.txt"),17,0));
    WIDE(w);
    CHECK(PathCompactPathExA(a,"C:\\Directory\\Sub\\File.txt",17,0));
    ANSI(a);
    CHECK(PathCompactPathExW(w,W("C:\\verylongfilename.txt"),13,0));
    WIDE(w);
    CHECK(PathCompactPathExA(a,"x🌱longname",7,0));
    ANSI(a);
    CHECK(PathCompactPathExW(w,W("x🌱longname"),6,0));
    WIDE(w);
    CHECK(PathCompactPathExA(a,"C:\\abc",7,0));
    ANSI(a);
    CHECK(PathCompactPathExA(a,a,3,0));
    ANSI(a);
    w[1]='!';
    CHECK(PathCompactPathExW(w,W("file"),1,0) && !w[0] && w[1]=='!');
    WIDE(w);
    a[0]='!';
    CHECK(!PathCompactPathExA(a,"a",0,0) && a[0]=='!');
    CHECK(!PathCompactPathExW(w,0,10,0) && !PathCompactPathExA(0,"file",10,0));
    return 0;
}

static int url_a(const char* url,u32 capacity) {
    u32 count=capacity;
    a[0]='!'; a[capacity]='#';
    u32 status=PathCreateFromUrlA(url,a,&count,0);
    if (!number(status) || !number(count) || a[capacity]!='#') return 0;
    if (status) return a[0]=='!';
    return count<capacity && !a[count] && ansi(a);
}

static int url_w(const u16* url,u32 capacity) {
    u32 count=capacity;
    w[0]='!'; w[capacity]='#';
    u32 status=PathCreateFromUrlW(url,w,&count,0);
    if (!number(status) || !number(count) || w[capacity]!='#') return 0;
    if (status) return w[0]=='!';
    return count<capacity && !w[count] && wide(w);
}

static int urls(void) {
    CHECK(url_a("file:///C:/A%20B",7));
    CHECK(url_w(W("file:///C:/A%20B"),6));
    CHECK(url_a("FiLe://LOCALHOST/d:/a/%C3%A9/%F0%9F%8C%B1",260));
    CHECK(url_w(W("file:///d:/a/é/%F0%9F%8C%B1"),260));
    CHECK(url_a("file://files.example/share/one%20two+%2520.bin",260));
    CHECK(url_w(W("file:////server/share/資料%23x"),260));
    CHECK(url_a("file:/e|/dir/path",260));
    CHECK(url_w(W("file:C:\\Local\\file"),260));
    CHECK(url_a("file:///C:/%C3%A9",5));
    CHECK(url_w(W("file:///C:/é"),5));
    CHECK(url_a("https://example.invalid/a",42));
    CHECK(url_w(W("file:///C:/hidden%00more"),52));
    CHECK(url_a("file:///C:/%ff",260));
    u32 n=260;
    NUMBER(PathCreateFromUrlW(W("file:///C:/a"),w,&n,1));
    NUMBER(PathCreateFromUrlA("file:///C:/a",a,0,0));
    NUMBER(PathCreateFromUrlW(0,w,&n,0));
    CHECK(n==260);
    return 0;
}

int entry(void) {
    int result=ownership();
    if (!result) result=folder_matrix();
    if (!result) result=folder_lifetime();
    if (!result) result=lexical();
    if (!result) result=matching();
    if (!result) result=compacting();
    if (!result) result=urls();
    if (allocator) ((Release)allocator->methods[2])(allocator);
    return result;
}
