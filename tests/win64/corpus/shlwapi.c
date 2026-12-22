// SHLWAPI helpers that look at the disk, the registry and threads.
#include "compat.h"
#pragma clang diagnostic ignored "-Wdeprecated-non-prototype"

typedef struct { void** table; int references; } Object;
typedef struct { const BYTE* id; int offset; } Interface;
typedef DWORD (*Function)();
static HMODULE library, registry;
static Function find(const char* name) {
    Function f = (Function)GetProcAddress(library,name);
    if (!f) printf("missing %s\n",name);
    return f;
}
static HMODULE advapi;
#define CALL(name) ((Function)find(name))
#define YES(x) ((x) ? "yes" : "no")

static int add(Object* object) { return ++object->references; }
static int drop(Object* object) { return --object->references; }
static const BYTE stream_id[16] = {0x0c,0,0,0,0,0,0,0,0xc0,0,0,0,0,0,0,0x46}, other_id[16] = {1},
                  unknown_id[16] = {0,0,0,0,0,0,0,0,0xc0,0,0,0,0,0,0,0x46};
static LONG steps[3], step;
static DWORD worker(void* data) { steps[2] = InterlockedIncrement(&step); return *(int*)data; }
static DWORD before(void* data) { steps[0] = InterlockedIncrement(&step); return data != 0; }

int main(void) {
    library = LoadLibraryA("shlwapi.dll");
    advapi = LoadLibraryA("advapi32.dll");
    (void)registry;
    char text[MAX_PATH];

    // Paths
    strcpy(text,"kernel32.dll");
    char odd[] = "no-such-file.xyz";
    char system[MAX_PATH];
    ((Function)GetProcAddress(GetModuleHandleA("kernel32.dll"),"GetSystemDirectoryA"))(system,MAX_PATH);
    printf("on path: %s",YES(CALL("PathFindOnPathA")(odd,(void*)0)));
    // Not every prefix has the folders of an installation.
    CreateDirectoryA("C:\\Windows",0);
    CreateDirectoryA("C:\\Windows\\System32",0);
    strcpy(text,"System32");
    const char* places[] = {"C:\\nowhere","C:\\Windows",0};
    printf(" %s",YES(CALL("PathFindOnPathA")(text,places)));
    printf(" %s\n",YES(!strcmp(text,"C:\\Windows\\System32")));
    printf("file spec %d %d, same root %d %d %d\n",(int)CALL("PathIsFileSpecA")("a.txt"),(int)CALL("PathIsFileSpecA")("c:a.txt"),
           (int)CALL("PathIsSameRootA")("C:\\a\\b","c:\\x"),(int)CALL("PathIsSameRootA")("C:\\a","D:\\a"),
           (int)CALL("PathIsSameRootA")("a","a"));
    printf("long name %d %d %d\n",(int)CALL("PathIsLFNFileSpecA")("short.txt"),(int)CALL("PathIsLFNFileSpecA")("rather long.txt"),
           (int)CALL("PathIsLFNFileSpecA")("a.html5"));
    printf("server %d %d, share %d %d\n",(int)CALL("PathIsUNCServerA")("\\\\server"),(int)CALL("PathIsUNCServerA")("\\\\server\\share"),
           (int)CALL("PathIsUNCServerShareA")("\\\\server\\share"),(int)CALL("PathIsUNCServerShareA")("\\\\server\\share\\x"));
    const char* cases[] = {"C:\\a b\\x.dll,-12","\"C:\\a, b\\x.dll\",3","  x.ico  ","x.ico"};
    for (int i = 0; i < 4; ++i) {
        strcpy(text,cases[i]);
        const int index = (int)CALL("PathParseIconLocationA")(text);
        printf("icon [%s] %d\n",text,index);
    }
    printf("characters %d %d %d %d %d\n",(int)CALL("PathGetCharTypeA")('a'),(int)CALL("PathGetCharTypeA")('+'),
           (int)CALL("PathGetCharTypeA")('*'),(int)CALL("PathGetCharTypeA")('\\'),(int)CALL("PathGetCharTypeA")('|'));
    const char* suffixes[] = {".cab",".tar.gz",".gz"};
    const char* (*suffix)(const char*,const char**,int) = (void*)find("PathFindSuffixArrayA");
    printf("suffix %s %s\n",suffix("x.TAR.GZ",suffixes,3),YES(suffix("x.zip",suffixes,3)));

    const char* urls[] = {"file:///C:/a%20b%2fc","file://c:/a%20b","file://host/share/x","file://localhost/d|/x"};
    for (int i = 0; i < 4; ++i) {
        DWORD length = sizeof text;
        CALL("PathCreateFromUrlA")(urls[i],text,&length,0);
        printf("url %s\n",text);
    }

    // Text
    printf("span %d %d %d\n",(int)CALL("StrSpnA")("aabbc","ab"),(int)CALL("StrCSpnA")("hello world"," o"),(int)CALL("StrCSpnIA")("HELLO","l"));
    printf("compare %d %d %d\n",(int)CALL("StrCmpCA")("abc","abd"),(int)CALL("StrCmpICA")("ABC","abc"),(int)CALL("StrCmpNICA")("ABCx","abcy",3));
    strcpy(text,"ab");
    CALL("StrNCatA")(text,"cdef",3);
    char mnemonic[] = "Save && &Quit";
    const int key = (int)CALL("SHStripMneumonicA")(mnemonic) & 0xff;
    printf("append %s, mnemonic %s %c\n",text,mnemonic,key);
    WCHAR wide[8];
    const int whole = (int)CALL("SHAnsiToUnicode")("hello",wide,8), cut = (int)CALL("SHAnsiToUnicode")("hello",wide,3);
    printf("convert %d %d %d%d\n",whole,cut,wide[1] == 'e',wide[2] == 0);

    // The registry. A value of the user's key wins over the machine's.
    const HANDLE user = (HANDLE)0x80000001ull, machine = (HANDLE)0x80000002ull;
    const char* place = "Software\\TransmuteShlwapi";
    printf("set %d %d\n",(int)CALL("SHRegSetUSValueA")(place,"both",1,"user",5,2),(int)CALL("SHRegSetUSValueA")(place,"both",1,"machine",8,8));
    CALL("SHRegSetUSValueA")(place,"one",1,"machine",8,8);
    HANDLE keys = 0;
    const int opened = (int)CALL("SHRegOpenUSKeyA")(place,0x20019,(void*)0,&keys,0);
    printf("open %d %s",opened,YES(keys));
    for (int i = 0; i < 3; ++i) {
        const char* names[] = {"both","one","none"};
        DWORD size = sizeof text;
        strcpy(text,"?");
        const int error = (int)CALL("SHRegQueryUSValueA")(keys,names[i],(void*)0,text,&size,0,"default",8);
        printf(", %d %s",error,text);
    }
    DWORD size = sizeof text;
    CALL("SHRegQueryUSValueA")(keys,"both",(void*)0,text,&size,1,(void*)0,0);
    printf(", %s\n",text);
    printf("close %d\n",(int)CALL("SHRegCloseUSKey")(keys));
    HANDLE copy = 0;
    ((Function)GetProcAddress(advapi,"RegCreateKeyA"))(user,"Software\\TransmuteCopy",&copy);
    printf("copy %d",(int)CALL("SHCopyKeyA")(machine,place,copy,0));
    size = sizeof text;
    CALL("SHGetValueA")(copy,(void*)0,"one",(void*)0,text,&size);
    printf(" %s\n",text);
    CALL("SHRegSetPathA")(copy,(void*)0,"path","C:\\Windows\\notepad.exe",0);
    CALL("SHRegGetPathA")(copy,(void*)0,"path",text,0);
    printf("path %s",text);
    size = sizeof text;
    ((Function)GetProcAddress(advapi,"RegQueryValueExA"))(copy,"path",(void*)0,(void*)0,text,&size);
    printf(" from %s\n",text);
    CALL("SHDeleteKeyA")(user,"Software\\TransmuteCopy");
    CALL("SHDeleteKeyA")(user,place);
    CALL("SHDeleteKeyA")(machine,place);

    // Threads: the second routine ends before the call returns.
    int code = 41;
    HANDLE thread = 0;
    const int made = (int)CALL("SHCreateThreadWithHandle")(worker,&code,0,before,&thread);
    steps[1] = steps[0] == 1;
    WaitForSingleObject(thread,INFINITE);
    DWORD result = 0;
    GetExitCodeThread(thread,&result);
    printf("thread %d %d %d %d %lu\n",made,(int)steps[0],(int)steps[1],(int)steps[2],result);
    LONG references = 0;
    HANDLE reference = 0, current = 0;
    CALL("SHCreateThreadRef")(&references,&reference);
    CALL("SHSetThreadRef")(reference);
    printf("reference %d",(int)references);
    printf(" %d",(int)CALL("SHGetThreadRef")(&current));
    printf(" %s %d\n",YES(current == reference),(int)references);
    CALL("IUnknown_AtomicRelease")(&current);
    CALL("SHSetThreadRef")((void*)0);
    CALL("IUnknown_AtomicRelease")(&reference);
    printf("released %d %s\n",(int)references,YES(reference));

    // Interfaces
    void* table[3] = {0,(void*)add,(void*)drop};
    Object objects[2] = {{table,1},{table,1}};
    const Interface interfaces[] = {{stream_id,sizeof(Object)},{0,0}};
    void* out = 0;
    Function search = (Function)GetProcAddress(library,(const char*)219);
    DWORD found = search(objects,interfaces,stream_id,&out);
    printf("search %x %d %d",found,(int)(out == &objects[1]),objects[1].references);
    found = search(objects,interfaces,other_id,&out);
    printf(", %x %d",found,(int)(out != 0));
    found = search(objects,interfaces,unknown_id,&out);
    printf(", %x %d\n",found,(int)(out == &objects[1]));

    // A shared block
    const DWORD process = GetCurrentProcessId();
    void* (*allocate)(const void*,DWORD,DWORD) = (void*)find("SHAllocShared");
    char* (*lock)(void*,DWORD) = (void*)find("SHLockShared");
    void* block = allocate("shared",7,process);
    printf("shared %s",lock(block,process));
    printf(" %d\n",(int)CALL("SHFreeShared")(block,process));
    printf("system %d %d %d\n",(int)CALL("IsOS")(1),(int)CALL("IsOS")(2),(int)CALL("AssocIsDangerousA")(".EXE"));
    return 0;
}
