// Kernel services at the edges: resource updates, initialization files, heap
// locks and movable blocks, serial port strings, tapes and calendars.
#include "compat.h"
#pragma clang diagnostic ignored "-Wdeprecated-non-prototype"

typedef int (*Function)();
typedef void* (*Pointer)();
static HMODULE kernel;
static void* find(HMODULE library, const char* name) {
    void* f = GetProcAddress(library,name);
    if (!f) printf("missing %s\n",name);
    return f;
}
static int starts(const char* text, const char* prefix) {
    while (*prefix && *text == *prefix) { ++text; ++prefix; }
    return !*prefix;
}
static int contains(const char* text, const char* part) {
    for (; *text; ++text) if (starts(text,part)) return 1;
    return 0;
}
#define CALL(name) ((Function)find(kernel,#name))
#define GET(name) ((Pointer)find(kernel,#name))
#define CHECK(c) do { if (!(c)) { printf("line %d: error %lu\n",__LINE__,GetLastError()); return 1; } } while (0)
#define FAILS(call,code) do { SetLastError(0); CHECK(!(call) && GetLastError() == (code)); } while (0)

static void* heap;
static volatile LONG allocated;
static DWORD allocate(void* unused) {
    (void)unused;
    void* block = GET(HeapAlloc)(heap,0,(size_t)40);
    InterlockedIncrement(&allocated);
    CALL(HeapFree)(heap,0,block);
    return 0;
}

static int heaps(void) {
    heap = GET(HeapCreate)(0,(size_t)0,(size_t)0);
    CHECK(heap && CALL(HeapLock)(heap) && CALL(HeapLock)(heap));
    HANDLE thread = CreateThread(0,0,allocate,0,0,0);
    const DWORD waited = WaitForSingleObject(thread,100);
    const LONG early = allocated;
    CHECK(CALL(HeapUnlock)(heap) && allocated == early && CALL(HeapUnlock)(heap));
    CHECK(WaitForSingleObject(thread,10000) == 0);
    printf("locked: wait %#lx, allocated %ld then %ld\n",waited,early,allocated);
    FAILS(CALL(HeapUnlock)(heap),288);
    CHECK(CALL(HeapDestroy)(heap));
    FAILS(CALL(HeapLock)(heap),6);

    // Movable blocks
    void* block = GET(GlobalAlloc)(2,(size_t)100);
    char* text = GET(GlobalLock)(block);
    CHECK(block && text && (void*)text != block && GET(GlobalHandle)(text) == block);
    strcpy(text,"kept");
    CHECK(GET(GlobalLock)(block) == text && CALL(GlobalFlags)(block) == 2);
    CHECK(GET(GlobalReAlloc)(block,(size_t)50000,2) == block);
    text = GET(GlobalLock)(block);
    printf("moved: %s, locks %d\n",text,CALL(GlobalFlags)(block));
    CHECK(CALL(GlobalUnlock)(block) && CALL(GlobalUnlock)(block));
    FAILS(CALL(GlobalUnlock)(block),0);
    FAILS(CALL(GlobalUnlock)(block),158);
    CHECK(GET(GlobalReAlloc)(block,(size_t)0,2) == block);
    printf("discarded: %#x, size %d\n",CALL(GlobalFlags)(block),CALL(GlobalSize)(block));
    FAILS(CALL(GlobalLock)(block),157);
    CHECK(!GET(GlobalFree)(block));
    FAILS(CALL(GlobalSize)(block),6);
    // A fixed block becomes movable with GMEM_MODIFY, a local one does not.
    void* fixed = GET(GlobalAlloc)(0x40,(size_t)16);
    CHECK(CALL(GlobalUnlock)(fixed));
    void* converted = GET(GlobalReAlloc)(fixed,(size_t)0,0x82);
    CHECK(converted && converted != fixed && CALL(GlobalSize)(converted) == 16 && !GET(GlobalFree)(converted));
    fixed = GET(LocalAlloc)(0x40,(size_t)16);
    CHECK(GET(LocalReAlloc)(fixed,(size_t)0,0x82) == fixed && !GET(LocalFree)(fixed));
    return 0;
}

static int profiles(void) {
    static const char contents[] = "; caf\xe9\r\n[One]\r\na=\"quoted\"\rbare\nb = 2 \n[Two]\n=nameless\n";
    char text[200];
    DWORD count;
    // A path is relative to the current directory, a bare name to Windows.
    HANDLE file = GET(CreateFileA)("fx-base.ini",GENERIC_WRITE,0,0,CREATE_ALWAYS,0,(void*)0);
    CHECK(file != INVALID_HANDLE_VALUE && CALL(WriteFile)(file,contents,(DWORD)sizeof contents-1,&count,0) && CloseHandle(file));
    CHECK(CALL(GetPrivateProfileStringA)("one","A","",text,200,".\\fx-base.ini") == 6);
    printf("%s, %d",text,CALL(GetPrivateProfileIntA)("One","b",7,".\\fx-base.ini"));
    printf(", %d\n",CALL(GetPrivateProfileIntA)("One","b",7,"fx-base.ini"));
    int n = CALL(GetPrivateProfileSectionA)("One",text,200,".\\fx-base.ini");
    for (int i = 0; i < n; ++i) if (!text[i]) text[i] = '|';
    printf("%s (%d)\n",text,n);
    CHECK(CALL(GetPrivateProfileSectionNamesA)(text,8,".\\fx-base.ini") == 6);
    CHECK(CALL(WritePrivateProfileStringA)("One","c","-3",".\\fx-base.ini"));
    printf("%d\n",CALL(GetPrivateProfileIntA)("One","c",0,".\\fx-base.ini"));
    CHECK(CALL(WritePrivateProfileStringA)("One",0,0,".\\fx-base.ini"));
    file = GET(CreateFileA)("fx-base.ini",GENERIC_READ,1,0,OPEN_EXISTING,0,(void*)0);
    CHECK(CALL(ReadFile)(file,text,199,&count,0));
    text[count] = 0;
    printf("%lu bytes, %#x\n",count,(BYTE)text[5]); // the comment is as it was
    // Nobody can write while the file is open without write sharing.
    FAILS(CALL(WritePrivateProfileStringA)("One","c","4",".\\fx-base.ini"),32);
    CloseHandle(file);

    BYTE data[5] = {1,2,3,0xfe,5}, back[5] = {0};
    CHECK(CALL(WritePrivateProfileStructA)("S","k",data,5,".\\fx-base.ini"));
    CHECK(CALL(GetPrivateProfileStringA)("S","k","",text,200,".\\fx-base.ini"));
    printf("structure %s",text);
    CHECK(CALL(GetPrivateProfileStructA)("S","k",back,5,".\\fx-base.ini") && !memcmp(data,back,5));
    FAILS(CALL(GetPrivateProfileStructA)("S","k",back,4,".\\fx-base.ini"),24);
    CHECK(CALL(WritePrivateProfileStringA)("S","k","010203FE0508",".\\fx-base.ini"));
    FAILS(CALL(GetPrivateProfileStructA)("S","k",back,5,".\\fx-base.ini"),13);
    printf(", damaged\n");
    CALL(DeleteFileA)("fx-base.ini");
    return 0;
}

static int resources(void) {
    char self[MAX_PATH];
    CHECK(GetModuleFileNameA(0,self,MAX_PATH) && CALL(CopyFileA)(self,"fx-copy.exe",0));
    static const char first[] = "first resource", second[3000] = "second";
    void* update = GET(BeginUpdateResourceA)("fx-copy.exe",0);
    CHECK(update);
    CHECK(CALL(UpdateResourceA)(update,(const char*)10,"named",0x409,first,(DWORD)sizeof first));
    // A message table: IDs 5 to 6 as UTF-16 and bytes, and 0x40000001
    static const unsigned char table[] = {2,0,0,0, 5,0,0,0, 6,0,0,0, 28,0,0,0, 1,0,0,0x40, 1,0,0,0x40, 52,0,0,0,
        12,0,1,0, 'a',0,'%',0,'1',0,0,0, 12,0,0,0, 's','i','x',13,10,0,0,0, 8,0,0,0, 'b','i','g',0};
    CHECK(CALL(UpdateResourceA)(update,(const char*)11,(const char*)1,0x409,table,(DWORD)sizeof table));
    CHECK(CALL(UpdateResourceA)(update,"kind",(const char*)7,0,second,(DWORD)sizeof second));
    CHECK(CALL(EndUpdateResourceA)(update,0));
    HMODULE module = LoadLibraryExA("fx-copy.exe",0,2);
    CHECK(module);
    void* found = GET(FindResourceA)(module,"NAMED",(const char*)10);
    CHECK(found && CALL(SizeofResource)(module,found) == sizeof first);
    printf("%s",(char*)GET(LockResource)(GET(LoadResource)(module,found)));
    found = GET(FindResourceA)(module,"#7","KIND");
    CHECK(found && CALL(SizeofResource)(module,found) == sizeof second);
    printf(", %s\n",(char*)GET(LockResource)(GET(LoadResource)(module,found)));
    char text[64];
    const size_t inserts[] = {(size_t)"rgument"};
    CHECK(CALL(FormatMessageA)(0x2800,module,5,0,text,64,inserts) == 8 && !strcmp(text,"argument"));
    CHECK(CALL(FormatMessageA)(0x1800,module,6,0,text,64,(void*)0) == 5 && !strcmp(text,"six\r\n"));
    CHECK(CALL(FormatMessageA)(0x800,module,0x40000001,0,text,64,(void*)0) == 3 && !strcmp(text,"big"));
    FAILS(CALL(FormatMessageA)(0x800,module,7,0,text,64,(void*)0),317);
    CHECK(CALL(FormatMessageA)(0x1800,module,1400,0,text,64,(void*)0) > 10); // from the system instead
    FreeLibrary(module);

    // Discarded changes, then a removal
    CHECK((update = GET(BeginUpdateResourceA)("fx-copy.exe",1)) && CALL(EndUpdateResourceA)(update,1));
    CHECK((update = GET(BeginUpdateResourceA)("fx-copy.exe",0)));
    CHECK(CALL(UpdateResourceA)(update,(const char*)10,"named",0x409,(void*)0,0));
    FAILS(CALL(UpdateResourceA)(update,(const char*)10,"named",0x409,(void*)0,0),87);
    CHECK(CALL(EndUpdateResourceA)(update,0));
    CHECK((module = LoadLibraryExA("fx-copy.exe",0,2)));
    CHECK(!GET(FindResourceA)(module,"NAMED",(const char*)10) && GET(FindResourceA)(module,(const char*)7,"kind"));
    FreeLibrary(module);
    DWORD type = 9;
    CHECK(CALL(GetBinaryTypeA)("fx-copy.exe",&type) && type == 6);
    CHECK(CALL(DeleteFileA)("fx-copy.exe"));
    FAILS(CALL(BeginUpdateResourceA)("fx-copy.exe",0),2);
    printf("resources done\n");
    return 0;
}

typedef struct { DWORD length, baud, flags; unsigned short reserved, xon, xoff; BYTE bits, parity, stop, rest[7]; } Dcb;
// Locks to the end of all files, as Crashpad takes them, and names of mappings
static int locks(void) {
    struct { size_t internal[2]; DWORD low, high; void* event; } at = {{0,0},0,0,0};
    void* file = GET(CreateFileA)("fx-lock",0xc0000000,3,(void*)0,2,0,(void*)0);
    void* other = GET(CreateFileA)("fx-lock",0xc0000000,3,(void*)0,3,0,(void*)0);
    CHECK(CALL(LockFileEx)(file,2,0,~0u,~0u,&at));
    FAILS(CALL(LockFileEx)(other,3,0,~0u,~0u,&at),33);
    FAILS(CALL(LockFile)(other,0,0x90000000,1,0),33);
    CHECK(CALL(UnlockFileEx)(file,0,~0u,~0u,&at) && CALL(LockFileEx)(other,1,0,~0u,~0u,&at));
    CHECK(CALL(UnlockFile)(other,0,0,~0u,~0u) && CALL(LockFile)(file,0,0x90000000,16,0) && CALL(LockFile)(other,0,0,16,0));
    FAILS(CALL(LockFile)(file,2,0,~0u,~0u),307);
    CHECK(CALL(LockFile)(file,100,0,0,0) && CALL(LockFile)(file,90,0,10,0) && !CALL(LockFile)(file,98,0,4,0));

    DWORD written;
    char name[260];
    CHECK(CALL(WriteFile)(other,"mapped",6,&written,(void*)0));
    void* section = GET(CreateFileMappingA)(file,(void*)0,2,0,0,(char*)0);
    char* view = GET(MapViewOfFile)(section,4,0,0,(size_t)0);
    CHECK(view && CALL(K32GetMappedFileNameA)((void*)-1,view+3,name,260) > 20);
    printf("mapped %d",starts(name,"\\Device\\HarddiskVolume1\\") && contains(name,"\\fx-lock"));
    CHECK(CALL(K32GetMappedFileNameA)((void*)-1,kernel,name,260) && starts(name,"\\Device\\"));
    CHECK(!CALL(K32GetMappedFileNameA)((void*)-1,GET(VirtualAlloc)((void*)0,(size_t)4096,0x3000,4),name,260));
    printf(", map section %d\n",find(GetModuleHandleA("ntdll.dll"),"NtMapViewOfSection") != 0);
    CHECK(CALL(UnmapViewOfFile)(view) && CALL(CloseHandle)(section) && CALL(CloseHandle)(file) && CALL(CloseHandle)(other));
    return !CALL(DeleteFileA)("fx-lock");
}
static int calendar(char* text) { printf("calendar %s\n",text); return 1; }

int main(void) {
    kernel = GetModuleHandleA("kernel32.dll");
    if (heaps() || profiles() || resources() || locks()) return 1;

    Dcb dcb = {sizeof dcb};
    DWORD timeouts[5] = {9,9,9,9,9};
    CHECK(CALL(BuildCommDCBA)("96,n,8,1,p",&dcb));
    printf("%lu %lx %d %d %d, ",dcb.baud,dcb.flags,dcb.bits,dcb.parity,dcb.stop);
    CHECK(CALL(BuildCommDCBAndTimeoutsA)("COM3: baud=1200 parity=e data=7 stop=1.5 xon=on dtr=hs to=on",&dcb,timeouts));
    printf("%lu %lx %d %d %d, %lu %lu\n",dcb.baud,dcb.flags,dcb.bits,dcb.parity,dcb.stop,timeouts[0],timeouts[4]);
    FAILS(CALL(BuildCommDCBA)("baud=12 speed=1",&dcb),87);
    printf("tape %d %d\n",CALL(GetTapeStatus)((HANDLE)0),CALL(PrepareTape)(CreateThread(0,0,allocate,0,4,0),0,0));
    CHECK(CALL(EnumCalendarInfoA)(calendar,0x409,1,4)); // CAL_SERASTRING
    printf("locale %x %x\n",CALL(ConvertDefaultLocale)(0x400),CALL(ConvertDefaultLocale)(9));

    CHECK(CALL(CreateDirectoryExA)("C:\\","fx-like",(void*)0) && CALL(RemoveDirectoryA)("fx-like"));
    FAILS(CALL(CreateDirectoryExA)("fx-none","fx-like",(void*)0),2);
    typedef struct { void* next; void* pad; } Item;
    static __attribute__((aligned(16))) Item head, items[3];
    CALL(InitializeSListHead)(&head);
    items[0].next = &items[1]; items[1].next = &items[2];
    GET(InterlockedPushListSListEx)(&head,&items[0],&items[2],3);
    printf("list %d %d\n",CALL(QueryDepthSList)(&head),GET(InterlockedPopEntrySList)(&head) == &items[0]);
    return 0;
}
