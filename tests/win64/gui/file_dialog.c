#include "api.h"

// Public OPENFILENAME layout for 64-bit callers, independent of host headers.
typedef struct {
    u32 size;
    handle owner,instance;
    const void* filter;
    void* custom;
    u32 maxCustom,index;
    void* file;
    u32 maxFile;
    void* title;
    u32 maxTitle;
    const void* initial;
    const void* caption;
    u32 flags;
    u16 offset,extension;
    const void* defExt;
    u64 data;
    void *hook,*templ,*reserved;
    u32 dword,flagsEx;
} ofn;
_Static_assert(sizeof(ofn)==152 && __builtin_offsetof(ofn,offset)==100 &&
               __builtin_offsetof(ofn,reserved)==136,"Win64 OPENFILENAME");
IMPORT int GetOpenFileNameW(ofn*);
IMPORT int GetOpenFileNameA(ofn*);
IMPORT int GetSaveFileNameW(ofn*);
IMPORT int GetSaveFileNameA(ofn*);
IMPORT u32 CommDlgExtendedError(void);
IMPORT u32 GetCurrentDirectoryW(u32,u16*);

enum {
    overlay=2, noChange=8, multi=0x200, pathExists=0x800, fileExists=0x1000,
    createPrompt=0x2000, different=0x400, explorer=0x80000,
    invalidName=0x3002, tooSmall=0x3003, noChoice=0xffff
};
static ofn o;
static u16 file[128],title[64],custom[32];
static char narrow[128],caption[64];
static const u16 base[]=L"C:\\Docs Ω";
static const u16 filters[]=L"Text\0*.txt\0Data\0*.data;*.bin\0";
#define FILEPATH L"C:\\Docs Ω\\input🧪.data"
#define UNITS(w) ((u32)(sizeof(w)/sizeof(u16)-1))

static void copy(u16* dst,const u16* src) {
    while ((*dst++=*src++)) {}
}
static int same(const u16* a,const u16* b) {
    while (*a==*b) { if (!*a) return 1; ++a; ++b; }
    return 0;
}
static int ascii(const char* a,const char* b) {
    while (*a==*b) { if (!*a) return 1; ++a; ++b; }
    return 0;
}
static void reset(u32 flags) {
    for (u32 i=0;i<sizeof(o);++i) ((volatile u8*)&o)[i]=0;
    o.size=sizeof(o);
    o.file=file;
    o.maxFile=128;
    o.title=title;
    o.maxTitle=64;
    o.initial=base;
    o.caption=W("Choose file");
    o.flags=flags|explorer|noChange;
    o.offset=0xffee;
    o.extension=0xffcc;
    file[0]=0;
    file[1]=0x1234;
    copy(title,W("unchanged"));
}
static int untouched(void) {
    return o.offset==0xffee && o.extension==0xffcc && same(title,W("unchanged"));
}
static int failure(u32 expected) {
    return !GetOpenFileNameW(&o) && CommDlgExtendedError()==expected &&
           CommDlgExtendedError()==expected && untouched();
}

static u32 worker(void* unused) {
    (void)unused;
    // Any thread may open a dialog. CommDlgExtendedError is per thread: a
    // new thread starts clear and sees only its own failure.
    if (CommDlgExtendedError() || GetOpenFileNameW(&o) || CommDlgExtendedError()!=1) return 1;
    o.size=sizeof(o)+1;
    if (GetOpenFileNameW(&o) || CommDlgExtendedError()!=1) return 2;
    o.size=151;
    return 0;
}

static int invalid_inputs(void) {
    reset(0);
    o.size=151;
    if (!failure(1)) return 1;
    handle job=CreateThread(0,0,worker,0,0,0);
    u32 result=1;
    if (!job || WaitForSingleObject(job,5000) || !GetExitCodeThread(job,&result) ||
        result || !CloseHandle(job) || CommDlgExtendedError()!=1) return 40;
    o.size=sizeof(o);
    o.flags|=0x20; // OFN_ENABLEHOOK, no hook
    if (!failure(11)) return 2;
    reset(0);
    o.owner=(handle)0x54321;
    if (!failure(noChoice) || GetLastError()!=1400) return 3;
    reset(0);
    copy(file,W("stale"));
    o.maxFile=5; // No terminator within nMaxFile.
    if (!failure(invalidName) || !same(file,W("stale"))) return 4;
    reset(0);
    o.file=0;
    if (!failure(2)) return 5;
    reset(0);
    o.filter=filters;
    o.custom=custom;
    copy(custom,W("chosen"));
    o.maxCustom=7; // No space for the second custom string.
    if (!failure(2)) return 6;

    // A real 4 KiB boundary. A filter label, pattern and both terminators
    // are required. No AppKit initialization or event consumption on error.
    u16* page=VirtualAlloc(0,8192,MEM_COMMIT|MEM_RESERVE,PAGE_READWRITE);
    u32 old=0;
    if (!page || !VirtualProtect(page+2048,4096,1,&old)) return 7;
    reset(0);
    copy(page+2042,W("a"));
    page[2044]='*'; page[2045]='.'; page[2046]='b'; page[2047]=0;
    o.filter=page+2042; // The second NUL would be on a no-access page.
    if (!failure(2)) return 8;
    reset(0);
    o.file=page+2047;
    o.maxFile=2;
    page[2047]='X';
    if (!failure(2)) return 9;
    if (!VirtualFree(page,0,MEM_RELEASE)) return 10;
    return 0;
}

static int round_trip(void) {
    reset(pathExists|overlay);
    o.defExt=W("txt");
    o.filter=filters;
    if (!GetSaveFileNameW(&o) || !same(file,W("C:\\Docs Ω\\new Ω.txt")) ||
        !same(title,W("new Ω.txt")) || o.index!=1 || (o.flags&different) ||
        o.offset!=UNITS(L"C:\\Docs Ω\\") || o.extension!=UNITS(L"C:\\Docs Ω\\new Ω.")) return 30;
    // The dialog returns a name alone. Only this guest call should create it.
    handle f=CreateFileW(file,0x40000000,0,0,1,0,0);
    u32 n=0;
    if (f==(handle)-1 || !WriteFile(f,"guest",5,&n,0) || n!=5 || !CloseHandle(f)) return 31;

    reset(fileExists);
    o.size=136; // OPENFILENAME v4.00
    o.file=narrow; o.title=caption;
    o.initial="C:\\Docs Ω"; o.caption="Open";
    o.filter="Text\0*.txt\0";
    if (!GetOpenFileNameA(&o) || !ascii(narrow,"C:\\Docs Ω\\new Ω.txt") ||
        !ascii(caption,"new Ω.txt") || o.offset!=sizeof("C:\\Docs Ω\\")-1 ||
        o.extension!=sizeof("C:\\Docs Ω\\new Ω.")-1) return 32;
    reset(pathExists|overlay);
    narrow[0]=0;
    o.file=narrow; o.title=caption;
    o.initial="C:\\Docs Ω"; o.caption="Save as"; o.defExt="txt";
    if (!GetSaveFileNameA(&o) || !ascii(narrow,"C:\\Docs Ω\\as.bin") ||
        !ascii(caption,"as.bin") || !(o.flags&different)) return 33;
    return 0;
}

u32 entry(void) {
    int code=invalid_inputs();
    if (code) return code;
    reset(fileExists);
    copy(file,W("stale.txt"));
    o.filter=filters;
    o.index=2;
    o.custom=custom;
    o.maxCustom=32;
    copy(custom,W("chosen"));
    copy(custom+7,W("*.old"));
    o.defExt=W("txt");
    if (!GetOpenFileNameW(&o)) {
        if (CommDlgExtendedError()!=noChoice || GetLastError()!=1459 ||
            !same(file,W("stale.txt")) || !untouched()) return 11;
        return PRINT("GUI file dialog requires selection OK\n") ? 0 : 12;
    }
    if (!same(file,FILEPATH) || !same(title,W("input🧪.data")) ||
        o.index!=2 || !same(custom,W("chosen")) || !same(custom+7,W("*.data;*.bin")) ||
        o.offset!=UNITS(L"C:\\Docs Ω\\") || o.extension!=UNITS(L"C:\\Docs Ω\\input🧪.") ||
        !(o.flags&different)) return 13;
    handle f=CreateFileW(file,0x80000000,1,0,3,0,0);
    u8 data[8]={0};
    u32 done=0;
    if (f==(handle)-1 || !ReadFile(f,data,sizeof(data),&done,0) ||
        done!=4 || data[0]!='S' || data[3]!='D' || !CloseHandle(f)) return 14;

    reset(fileExists);
    copy(file,W("stale.txt"));
    if (!failure(0) || !same(file,W("stale.txt"))) return 15;
    if (!failure(0) || !same(file,W("stale.txt"))) return 16;
    reset(fileExists);
    if (!failure(invalidName) || file[0]) return 17; // empty input
    for (int i=0;i<6;++i) {
        reset(fileExists);
        if (!failure(invalidName) || file[0]) return 18+i;
    }
    reset(fileExists);
    o.maxFile=3;
    if (!failure(tooSmall) || file[0]!=UNITS(FILEPATH)+1 || file[1]!=0x1234) return 24;
    reset(fileExists);
    o.maxTitle=2;
    if (!failure(tooSmall) || file[0]) return 25;
    reset(fileExists);
    o.filter=filters;
    o.custom=custom; o.maxCustom=9; o.index=2;
    copy(custom,W("chosen")); custom[7]=0;
    if (!failure(tooSmall) || file[0] || custom[7]) return 26;
    reset(fileExists);
    narrow[0]=0; narrow[1]='x';
    o.file=narrow; o.maxFile=1;
    o.initial="C:\\Docs Ω"; o.caption="Open"; o.title=0;
    if (GetOpenFileNameA(&o) || CommDlgExtendedError()!=tooSmall || narrow[0] || narrow[1]!='x' ||
        !untouched()) return 41;
    u16* page=VirtualAlloc(0,8192,MEM_COMMIT|MEM_RESERVE,PAGE_READWRITE);
    u32 old=0;
    if (!page || !VirtualProtect(page+2048,4096,PAGE_READONLY,&old)) return 42;
    reset(fileExists);
    page[2047]='X';
    o.title=page+2047;
    if (!failure(2) || GetLastError()!=998 || file[0] || page[2047]!='X' ||
        !VirtualFree(page,0,MEM_RELEASE)) return 43;
    reset(fileExists);
    // A fully qualified selection must not inherit a stale initial folder.
    o.initial=W("\\\\server\\stale");
    if (!GetOpenFileNameW(&o) || !same(file,FILEPATH)) return 45;
    page=VirtualAlloc(0,8192,MEM_COMMIT|MEM_RESERVE,PAGE_READWRITE);
    if (!page || !VirtualProtect(page+2048,4096,1,&old)) return 46;
    reset(fileExists);
    o.size=136;
    o.title=0;
    o.maxTitle=0;
    copy(file,W("C:\\Docs Ω\\existing.txt"));
    // The last 16 bytes of the modern record do not exist on a v4 caller.
    ofn* legacy=(ofn*)((u8*)page+4096-136);
    for (u32 i=0;i<136;++i) ((volatile u8*)legacy)[i]=((u8*)&o)[i];
    if (!GetOpenFileNameW(legacy) || !same(file,W("C:\\Docs Ω\\existing.txt")) ||
        legacy->offset!=UNITS(L"C:\\Docs Ω\\") ||
        legacy->extension!=UNITS(L"C:\\Docs Ω\\existing.") || !VirtualFree(page,0,MEM_RELEASE)) return 47;
    reset(fileExists|multi);
    if (!GetOpenFileNameW(&o) || !same(file,base) || o.offset!=UNITS(base)+1 ||
        !same(file+o.offset,W("space name.txt")) || o.extension || title[0]) return 27;
    u16* part=file+o.offset+UNITS(L"space name.txt")+1;
    if (!same(part,W("input🧪.data")) || part[UNITS(L"input🧪.data")+1]) return 28;

    code=round_trip();
    if (code) return code;
    reset(pathExists|overlay);
    if (GetSaveFileNameW(&o) || CommDlgExtendedError() || file[0] || !untouched()) return 34;
    if (!GetSaveFileNameW(&o) || !same(file,W("C:\\Docs Ω\\fresh.txt"))) return 35;
    reset(pathExists|overlay);
    if (!GetSaveFileNameW(&o) || !same(file,W("C:\\Docs Ω\\existing.txt"))) return 36;
    reset(pathExists|createPrompt);
    if (!GetOpenFileNameW(&o) || !same(file,W("C:\\Docs Ω\\maybe.txt"))) return 37;
    reset(pathExists);
    o.defExt=W("html");
    if (!GetSaveFileNameW(&o) || !same(file,W("C:\\Docs Ω\\page.htm"))) return 48;
    reset(pathExists|overlay);
    if (GetSaveFileNameW(&o) || CommDlgExtendedError()!=noChoice || GetLastError()!=1459 ||
        file[0] || !untouched()) return 38;
    u16 cwd[16];
    if (GetCurrentDirectoryW(16,cwd)!=3 || !same(cwd,W("C:\\"))) return 44;
    return PRINT("GUI guest file dialogs OK\n") ? 0 : 39;
}
