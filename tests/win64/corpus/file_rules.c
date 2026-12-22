// How files are found, shared, read and named, which waits another thread can
// end, mailslots and the user's own formats. Expectations are those of
// Microsoft Learn and of Wine's conformance tests for kernel32.
#include "compat.h"
#pragma clang diagnostic ignored "-Wdeprecated-non-prototype"

typedef int (*Function)();
typedef void* (*Pointer)();
static HMODULE kernel;
static void* find(const char* name) {
    void* f = GetProcAddress(kernel,name);
    if (!f) printf("missing %s\n",name);
    return f;
}
#define CALL(name) ((Function)find(#name))
#define GET(name) ((Pointer)find(#name))
#define CHECK(c) do { if (!(c)) { printf("line %d: error %lu\n",__LINE__,GetLastError()); return 1; } } while (0)
#define FAILS(call,code) do { SetLastError(0); CHECK(!(call) && GetLastError() == (code)); } while (0)
#define NONE(call,code) do { SetLastError(0); CHECK((call) == INVALID_HANDLE_VALUE && GetLastError() == (code)); } while (0)

enum { reading = 0x80000000u, writing = 0x40000000, attributes = 0x80 };
struct found { DWORD attributes; DWORD times[6], size[2], reserved[2]; char name[260], other[14]; char rest[16]; };
struct overlapped { size_t status, size; DWORD low, high; HANDLE event; };

static HANDLE open(const char* name, unsigned access, int share, int how) {
    return GET(CreateFileA)(name,access,share,0,how,0x80,(void*)0);
}
static int make(const char* name, const char* text) {
    DWORD done;
    HANDLE file = open(name,writing,0,2);
    CHECK(file != INVALID_HANDLE_VALUE && CALL(WriteFile)(file,text,(int)strlen(text),&done,(void*)0));
    CloseHandle(file);
    return 0;
}
static int list(const char* pattern) {
    struct found f;
    HANDLE search = GET(FindFirstFileA)(pattern,&f);
    printf("%s:",pattern);
    if (search == INVALID_HANDLE_VALUE) { printf(" error %lu\n",GetLastError()); return 0; }
    do printf(" %s",f.name); while (CALL(FindNextFileA)(search,&f));
    CHECK(GetLastError() == 18 && CALL(FindClose)(search));
    printf("\n");
    return 0;
}

static int searches(void) {
    CHECK(CALL(CreateDirectoryA)("C:\\rules",(void*)0) && CALL(SetCurrentDirectoryA)("C:\\rules"));
    CHECK(!make("one.txt","one") && !make("two.txt.bak","two") && !make("plain","plain"));
    CHECK(CALL(CreateDirectoryA)("sub",(void*)0));
    return 0;
}
static int patterns(void) {
    static const char* const all[] = {"*","*.*","*.","*.txt","*.t?t","?????","????????","one.txt","sub\\*","sub\\x","one.txt\\*","none\\*",0};
    for (int i = 0; all[i]; ++i) CHECK(!list(all[i]));
    return 0;
}

static int sharing(void) {
    // Rights to attributes only take no part in sharing.
    HANDLE only = open("one.txt",attributes,0,3), all = open("one.txt",reading|writing,0,3);
    CHECK(only != INVALID_HANDLE_VALUE && all != INVALID_HANDLE_VALUE);
    NONE(open("one.txt",reading,7,3),32);
    HANDLE more = open("one.txt",attributes,0,3);
    CHECK(more != INVALID_HANDLE_VALUE);
    CloseHandle(more); CloseHandle(all); CloseHandle(only);
    // Reading at the end, with and without a position of one's own.
    char text[8];
    DWORD done = 9;
    struct overlapped o = {0};
    HANDLE file = open("one.txt",reading,1,3);
    o.low = 1;
    CHECK(CALL(ReadFile)(file,text,8,&done,&o) && done == 2 && o.size == 2);
    CHECK(CALL(SetFilePointer)(file,0,(void*)0,1) == 3); // the position moved too
    CHECK(CALL(ReadFile)(file,text,8,&done,(void*)0) && done == 0);
    o.low = 3;
    FAILS(CALL(ReadFile)(file,text,8,&done,&o),38);
    CHECK(done == 0 && o.status == 0xc0000011);
    CloseHandle(file);
    // A mapped file keeps its name and its contents after its handle closed.
    file = open("one.txt",reading,1,3);
    HANDLE map = GET(CreateFileMappingA)(file,(void*)0,2,0,0,(void*)0);
    CloseHandle(file);
    const char* view = GET(MapViewOfFile)(map,4,0,0,(size_t)0);
    CHECK(map && view && view[0] == 'o');
    NONE(open("one.txt",writing,7,2),1224);
    CHECK(CALL(UnmapViewOfFile)(view) && CloseHandle(map));
    NONE(open("sub",reading,7,3),5);
    NONE(open("C:\\nul.d\\x",reading,7,3),3);
    HANDLE device = open("nul",reading,7,3);
    CHECK(CALL(GetFileType)(device) == 2);
    CloseHandle(device);
    printf("shared\n");
    return 0;
}

static int paths(void) {
    static const char* const all[] = {"x","..\\..\\x","\\x\\.\\y. ","C:x","c:/a//b/../c","\\\\server\\share\\a\\..\\..\\..","\\\\.\\C:\\a\\..\\b","\\\\?\\C:\\a\\.\\b","nul","sub\\con.txt","...","a...",0};
    for (int i = 0; all[i]; ++i) {
        char full[300], *part = 0;
        const DWORD size = (DWORD)CALL(GetFullPathNameA)(all[i],300,full,&part);
        printf("%s -> %s (%lu, %s)\n",all[i],full,size,part ? part : "-");
    }
    return 0;
}

static int slots(void) {
    static const char* const name = "\\\\.\\mailslot\\rules\\one";
    char text[8];
    DWORD done = 9, info[4];
    NONE(open(name,writing,7,3),2);
    NONE(GET(CreateMailslotA)("rules",0,0,(void*)0),123);
    HANDLE slot = GET(CreateMailslotA)(name,6,20,(void*)0);
    CHECK(slot != INVALID_HANDLE_VALUE);
    NONE(GET(CreateMailslotA)(name,0,0,(void*)0),183);
    FAILS(CALL(ReadFile)(slot,text,8,&done,(void*)0),121);
    HANDLE writer = open(name,writing,7,3);
    CHECK(writer != INVALID_HANDLE_VALUE && CALL(WriteFile)(writer,"first",5,&done,(void*)0) && done == 5);
    CHECK(CALL(WriteFile)(writer,"",0,&done,(void*)0));
    CHECK(!CALL(WriteFile)(writer,"too long",8,&done,(void*)0));
    CHECK(CALL(GetMailslotInfo)(slot,info,info+1,info+2,info+3));
    printf("slot: longest %lu, next %lu, %lu messages, timeout %lu\n",info[0],info[1],info[2],info[3]);
    FAILS(CALL(ReadFile)(slot,text,4,&done,(void*)0),122);
    CHECK(CALL(ReadFile)(slot,text,8,&done,(void*)0) && done == 5 && text[4] == 't');
    CHECK(CALL(ReadFile)(slot,text,8,&done,(void*)0) && done == 0);
    FAILS(CALL(WriteFile)(slot,"x",1,&done,(void*)0),5);
    CHECK(CloseHandle(slot));
    FAILS(CALL(WriteFile)(writer,"x",1,&done,(void*)0),2);
    CHECK(CloseHandle(writer));
    return 0;
}

static HANDLE pipe;
static volatile LONG cancelled;
static DWORD listen(void* unused) {
    (void)unused;
    if (!CALL(ConnectNamedPipe)(pipe,(void*)0)) cancelled = (LONG)GetLastError();
    return 0;
}
static int waits(void) {
    FAILS(CALL(CancelSynchronousIo)(GetCurrentThread()),1168);
    pipe = GET(CreateNamedPipeA)("\\\\.\\pipe\\rules",3,0,1,64,64,0,(void*)0);
    CHECK(pipe != INVALID_HANDLE_VALUE);
    HANDLE thread = CreateThread(0,0,listen,0,0,0);
    int tries = 0;
    while (!CALL(CancelSynchronousIo)(thread)) { CHECK(GetLastError() == 1168 && ++tries < 5000); CALL(Sleep)(1); }
    CHECK(WaitForSingleObject(thread,10000) == 0);
    printf("cancelled %ld\n",cancelled);
    CloseHandle(thread); CloseHandle(pipe);
    return 0;
}

static int requests(void) {
    // A finished request sets the event in its OVERLAPPED, and the result is
    // read from that structure whatever handle comes with it.
    DWORD done = 0;
    HANDLE event = GET(CreateEventA)((void*)0,1,0,(void*)0), file = GET(CreateFileA)("one.txt",reading|writing,0,0,3,0x40000080,(void*)0);
    CHECK(file != INVALID_HANDLE_VALUE);
    char text[8] = {0}, *pages = GET(VirtualAlloc)((void*)0,3*4096,0x3000,4);
    struct overlapped o = {0,0,1,0,event};
    if (!CALL(ReadFile)(file,text,2,(void*)0,&o)) CHECK(GetLastError() == 997);
    CHECK(WaitForSingleObject(event,1000) == 0 && CALL(GetOverlappedResult)(file,&o,&done,0) && done == 2);
    printf("%s",text);
    CHECK(CALL(GetOverlappedResult)((void*)0,&o,&done,1) && done == 2);
    CHECK(CALL(ResetEvent)(event));
    o.status = 0x103;
    FAILS(CALL(GetOverlappedResult)((void*)0,&o,&done,0),996);
    FAILS(CALL(GetOverlappedResultEx)((void*)0,&o,&done,5,0),258);
    FAILS(CALL(GetOverlappedResultEx)(file,&o,&done,5,0),258);
    // Pages that do not adjoin, as one request.
    unsigned long long elements[3] = {(size_t)(pages+8192),(size_t)pages,0};
    pages[8192] = 'x'; pages[0] = 'y';
    o.low = 0;
    CHECK(!CALL(WriteFileGather)(file,elements,8192,(void*)0,&o) && GetLastError() == 997);
    CHECK(CALL(GetOverlappedResult)(file,&o,&done,1) && done == 8192);
    elements[0] = (size_t)(pages+4096);
    pages[0] = 0;
    CHECK(!CALL(ReadFileScatter)(file,elements,8192,(void*)0,&o) && GetLastError() == 997);
    CHECK(CALL(GetOverlappedResult)(file,&o,&done,1) && done == 8192);
    printf(" %c%c",pages[4096],pages[0]);
    // An event that is none fails the request.
    o.event = (HANDLE)(size_t)0xdeac;
    FAILS(CALL(ReadFile)(file,text,2,(void*)0,&o),6);
    CloseHandle(file);
    file = open("one.txt",reading|writing,0,3);
    FAILS(CALL(ReadFileScatter)(file,elements,4096,(void*)0,&o),87);
    FAILS(CALL(WriteFile)(file,(void*)8,4,&done,(void*)0),1784);
    CloseHandle(file); CloseHandle(event);
    printf(" requests\n");
    return 0;
}

static int formats(void) {
    static const unsigned short when[8] = {2024,2,4,29,15,4,5,0};
    char text[64];
    FAILS(CALL(SetLocaleInfoA)(0x400,0x1f,(void*)0),87);
    FAILS(CALL(SetLocaleInfoA)(0x400,0x2a,"Day"),1004); // names of days are fixed
    CHECK(CALL(SetLocaleInfoA)(0x400,0x1f,"yyyy-MM-dd") && CALL(SetLocaleInfoA)(0x400,0xf,"'"));
    CHECK(CALL(SetLocaleInfoA)(0x400,0x11,"1") && CALL(SetLocaleInfoA)(0x400,0x29,"p"));
    CHECK(CALL(GetDateFormatA)(0x400,0,when,(void*)0,text,64));
    printf("%s",text);
    CHECK(CALL(GetDateFormatA)(0x400,0x80000000u,when,(void*)0,text,64));
    printf(", %s",text);
    CHECK(CALL(GetTimeFormatA)(0x400,0,when,(void*)0,text,64));
    printf(", %s",text);
    CHECK(CALL(GetNumberFormatA)(0x400,0,"1234567.891",(void*)0,text,64));
    printf(", %s",text);
    // The same values are in the registry, where the next process finds them.
    HMODULE registry = LoadLibraryA("advapi32.dll");
    DWORD size = sizeof text;
    CHECK(!((Function)GetProcAddress(registry,"RegGetValueA"))((size_t)0xffffffff80000001,"Control Panel\\International","sShortDate",2,(void*)0,text,&size));
    printf(", %s\n",text);
    return 0;
}

int main(void) {
    kernel = GetModuleHandleA("kernel32.dll");
    if (searches() || patterns() || sharing() || paths() || slots() || waits() || requests() || formats()) return 1;
    printf("done\n");
    return 0;
}
