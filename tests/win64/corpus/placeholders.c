// Address space placeholders and the extended allocation parameters, as
// memoryapi.h documents them.
#include "compat.h"
#include "exceptions.h"

#define RESERVE_PLACEHOLDER 0x40000
#define REPLACE_PLACEHOLDER 0x4000
#define COALESCE 1
#define PRESERVE 2
typedef struct { ULONG_PTR kind, value; } Extended;
typedef struct { ULONG_PTR lowest, highest, alignment; } Requirements;
typedef struct { BYTE* base; BYTE* allocation; DWORD first, part; size_t size; DWORD state, protect, type, pad; } Info;
_Static_assert(sizeof(Info) == 48, "MEMORY_BASIC_INFORMATION");
typedef BYTE* (*Allocate)(HANDLE,void*,size_t,DWORD,DWORD,Extended*,DWORD);
typedef BYTE* (*Map)(HANDLE,HANDLE,void*,ULONGLONG,size_t,DWORD,DWORD,Extended*,DWORD);
typedef BOOL (*Unmap)(HANDLE,void*,DWORD);
typedef BOOL (*UnmapPlain)(void*);
typedef HANDLE (*Section)(HANDLE,void*,DWORD,DWORD,DWORD,const char*);
typedef size_t (*Query)(void*,Info*,size_t);

static Query query;
static int is(BYTE* at, size_t size, DWORD state, DWORD type) {
    Info info;
    return query(at,&info,sizeof info) == sizeof info && info.base == at && info.allocation == at &&
           info.size == size && info.state == state && info.type == type;
}
#define CHECK(c) do { if (!(c)) { printf("line %d: error %lu\n",__LINE__,GetLastError()); return 1; } } while (0)
#define FAILS(call,code) do { SetLastError(0); CHECK(!(call) && GetLastError() == (code)); } while (0)

int main(void) {
    HMODULE base = GetModuleHandleA("kernelbase.dll"), kernel = GetModuleHandleA("kernel32.dll");
    if (!base) base = LoadLibraryA("kernelbase.dll");
    Allocate allocate = (Allocate)GetProcAddress(base,"VirtualAlloc2");
    Map map = (Map)GetProcAddress(base,"MapViewOfFile3");
    Unmap unmap = (Unmap)GetProcAddress(base,"UnmapViewOfFile2");
    UnmapPlain unmap_plain = (UnmapPlain)GetProcAddress(kernel,"UnmapViewOfFile");
    Section section = (Section)GetProcAddress(kernel,"CreateFileMappingA");
    query = (Query)GetProcAddress(kernel,"VirtualQuery");
    if (!allocate || !map || !unmap || !query) return 2;
    HANDLE self = GetCurrentProcess();
    const size_t page = 4096, half = 0x10000;

    // A placeholder can be split and joined, not used.
    BYTE* p = allocate(self,NULL,2*half,MEM_RESERVE|RESERVE_PLACEHOLDER,PAGE_NOACCESS,NULL,0);
    CHECK(p && is(p,2*half,MEM_RESERVE,0x20000));
    FAILS(allocate(self,NULL,half,MEM_RESERVE|RESERVE_PLACEHOLDER,PAGE_READWRITE,NULL,0),87);
    FAILS(VirtualAlloc(p,page,MEM_COMMIT,PAGE_READWRITE),487);
    FAILS(VirtualFree(p,2*half,MEM_RELEASE|PRESERVE),487);
    CHECK(VirtualFree(p,half,MEM_RELEASE|PRESERVE) && is(p,half,MEM_RESERVE,0x20000) && is(p+half,half,MEM_RESERVE,0x20000));
    FAILS(VirtualFree(p,half,MEM_RELEASE|COALESCE),487);
    CHECK(VirtualFree(p,2*half,MEM_RELEASE|COALESCE) && is(p,2*half,MEM_RESERVE,0x20000));
    printf("split and joined\n");

    // Memory takes the place of exactly one placeholder and gives it back.
    CHECK(VirtualFree(p,half,MEM_RELEASE|PRESERVE));
    FAILS(allocate(self,p,page,MEM_RESERVE|MEM_COMMIT|REPLACE_PLACEHOLDER,PAGE_READWRITE,NULL,0),487);
    CHECK(allocate(self,p,half,MEM_RESERVE|MEM_COMMIT|REPLACE_PLACEHOLDER,PAGE_READWRITE,NULL,0) == p);
    memset(p,0xcc,half);
    CHECK(VirtualFree(p,half,MEM_RELEASE|PRESERVE) && is(p,half,MEM_RESERVE,0x20000));
    CHECK(allocate(self,p,half,MEM_RESERVE|MEM_COMMIT|REPLACE_PLACEHOLDER,PAGE_READWRITE,NULL,0) == p && !p[0] && !p[half-1]);
    CHECK(VirtualFree(p,half,MEM_RELEASE|PRESERVE));
    printf("replaced by memory\n");

    // Views too: a ring buffer maps one section twice side by side.
    HANDLE ring = section(INVALID_HANDLE_VALUE,NULL,PAGE_READWRITE,0,half,NULL);
    CHECK(ring);
    CHECK(map(ring,self,p,0,half,REPLACE_PLACEHOLDER,PAGE_READWRITE,NULL,0) == p);
    CHECK(map(ring,NULL,p+half,0,half,REPLACE_PLACEHOLDER,PAGE_READWRITE,NULL,0) == p+half);
    CHECK(is(p,half,MEM_COMMIT,0x40000) && is(p+half,half,MEM_COMMIT,0x40000));
    memcpy(p+half-4,"ring buf",8);
    CHECK(!memcmp(p," buf",4) && !memcmp(p+2*half-4,"ring",4));
    FAILS(VirtualFree(p,half,MEM_RELEASE|PRESERVE),87);
    FAILS(unmap(NULL,p,PRESERVE),6);
    FAILS(unmap(self,p,MEM_RELEASE|PRESERVE),87);
    CHECK(unmap(self,p,PRESERVE) && is(p,half,MEM_RESERVE,0x20000));
    FAILS(unmap(self,p,PRESERVE),487);
    CHECK(unmap_plain(p+half) && VirtualFree(p,0,MEM_RELEASE));
    printf("replaced by views\n");

    // Such views need page alignment only, for the address and the offset.
    p = allocate(self,NULL,half,MEM_RESERVE|RESERVE_PLACEHOLDER,PAGE_NOACCESS,NULL,0);
    BYTE* whole = map(ring,self,NULL,0,0,0,PAGE_READWRITE,NULL,0);
    CHECK(p && whole);
    for (unsigned i = 0; i < half/page; ++i) whole[i*page] = (BYTE)(i+1);
    CHECK(VirtualFree(p+page,page,MEM_RELEASE|PRESERVE) && VirtualFree(p+2*page,3*page,MEM_RELEASE|PRESERVE));
    CHECK(map(ring,self,p+page,3*page,page,REPLACE_PLACEHOLDER,PAGE_READWRITE,NULL,0) == p+page && p[page] == 4);
    CHECK(map(ring,self,p+2*page,5*page,3*page,REPLACE_PLACEHOLDER,PAGE_READWRITE,NULL,0) == p+2*page);
    CHECK(p[2*page] == 6 && p[4*page] == 8);
    p[4*page] = 77; whole[3*page] = 66;
    CHECK(whole[7*page] == 77 && p[page] == 66);
    FAILS(map(ring,self,p-1,page,page,REPLACE_PLACEHOLDER,PAGE_READWRITE,NULL,0),1132);
    FAILS(map(ring,self,NULL,page,page,0,PAGE_READWRITE,NULL,0),1132);
    FAILS(unmap(self,whole,PRESERVE),487);
    CHECK(unmap(self,p+page,0) && unmap(self,p+2*page,0) && unmap(self,whole,0));
    CHECK(VirtualFree(p,0,MEM_RELEASE) && VirtualFree(p+5*page,0,MEM_RELEASE));
    printf("page aligned views\n");

    // Address requirements.
    Requirements limits = {0x20000000,0x2fffffff,0x100000};
    Extended extra[2] = {{1,(ULONG_PTR)&limits},{1,(ULONG_PTR)&limits}};
    BYTE* low = allocate(NULL,NULL,half,MEM_RESERVE,PAGE_READWRITE,extra,1);
    CHECK((ULONG_PTR)low >= limits.lowest && (ULONG_PTR)low+half-1 <= limits.highest && !((ULONG_PTR)low & 0xfffff));
    CHECK(VirtualFree(low,0,MEM_RELEASE));
    FAILS(allocate(self,NULL,half,MEM_RESERVE,PAGE_READWRITE,extra,2),87);
    FAILS(allocate(self,NULL,half,MEM_RESERVE,PAGE_READWRITE,NULL,1),87);
    FAILS(allocate(self,p,half,MEM_RESERVE,PAGE_READWRITE,extra,1),87);
    low = map(ring,self,NULL,0,0,0,PAGE_READWRITE,extra,1);
    CHECK((ULONG_PTR)low >= limits.lowest && (ULONG_PTR)low+half-1 <= limits.highest && unmap(self,low,0));
    limits.alignment = 0x18000;
    FAILS(allocate(self,NULL,half,MEM_RESERVE,PAGE_READWRITE,extra,1),87);
    limits.alignment = 0; limits.highest = 0x20000fff;
    FAILS(allocate(self,NULL,half,MEM_RESERVE,PAGE_READWRITE,extra,1),8);
    CloseHandle(ring);
    printf("address requirements\n");
    return 0;
}
