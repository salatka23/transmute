// SEC_IMAGE lays a program file out as the loader would, without loading it:
// plug-in hosts read a DLL's headers and exports from such a view.
#include "compat.h"
#pragma clang diagnostic ignored "-Wdeprecated-non-prototype"

typedef unsigned long long Va;
typedef Va (*Function)();
#define K(name) ((Function)GetProcAddress(kernel,#name))
typedef struct { Va base, allocation; DWORD first, partition; Va size; DWORD state, protection, type, padding; } Info;
static HMODULE kernel;
static HANDLE file;
static int marker = 5;

static Va map(DWORD flags) {
    Va section = K(CreateFileMappingW)(file,(Va)0,(Va)flags,(Va)0,(Va)0,(Va)0), view;
    if (!section) return 0;
    view = K(MapViewOfFile)(section,(Va)4,(Va)0,(Va)0,(Va)0);
    CloseHandle((HANDLE)section);
    return view;
}
static void describe(const char* what, Va address) {
    Info info;
    K(VirtualQuery)(address,&info,(Va)sizeof info);
    printf("%s: protection %02lx, at first %02lx, type %lx\n",what,info.protection,info.first,info.type);
}
static void refused(const char* what, HANDLE from, DWORD flags) {
    Va section;
    SetLastError(0);
    section = K(CreateFileMappingW)(from,(Va)0,(Va)flags,(Va)0,(Va)4096,(Va)0);
    printf("%s: %d, error %lu\n",what,section != 0,GetLastError());
    if (section) CloseHandle((HANDLE)section);
}

int main(void) {
    char path[260];
    Va loaded = (Va)GetModuleHandleA(0), first, second, code, data;
    int i, same = 1;
    DWORD old, length;
    kernel = GetModuleHandleA("kernel32.dll");
    GetModuleFileNameA(0,path,sizeof path);
    file = (HANDLE)K(CreateFileA)(path,(Va)0x80000000,(Va)5,(Va)0,(Va)3,(Va)0,(Va)0);
    first = map(0x01000002);
    second = map(0x11000002);
    if (!first || !second) return printf("no image: %lu\n",GetLastError()), 1;
    code = first+((Va)main-loaded);
    data = first+((Va)&marker-loaded);
    for (i = 0; i < 16; ++i) same &= ((char*)code)[i] == ((char*)main)[i];
    printf("signature %c%c, elsewhere %d, same code %d, own data %d\n",((char*)first)[0],((char*)first)[1],
        first != loaded,same,*(int*)data);
    describe("headers",first);
    describe("code",code);
    describe("code without SEC_IMAGE's right to run",second+(code-first));
    printf("writable %d\n",(int)K(VirtualProtect)(data,(Va)4,(Va)8,&old));
    *(int*)data = 9;
    printf("private %d %d %d\n",*(int*)data,*(int*)(second+(data-first)),marker);
    printf("unmapped %d %d\n",(int)K(UnmapViewOfFile)(first),(int)K(UnmapViewOfFile)(second+4096));
    describe("then",first);
    refused("image and commit",file,0x09000002);
    refused("no cache alone",file,0x10000002);
    refused("image without a file",(HANDLE)-1,0x01000002);
    refused("reserve",(HANDLE)-1,0x04000004);
    refused("commit",(HANDLE)-1,0x08000004);
    CloseHandle(file);
    file = (HANDLE)K(CreateFileA)("text",(Va)0xc0000000,(Va)0,(Va)0,(Va)2,(Va)0x04000000,(Va)0);
    for (i = 0; i < 100; ++i) WriteFile(file,"text",4,&length,0);
    K(SetLastError)((Va)0);
    first = map(0x01000002);
    printf("text file: %d, error %lu\n",first != 0,GetLastError());
    CloseHandle(file);
    return 0;
}
