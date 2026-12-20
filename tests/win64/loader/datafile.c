// The same PE is used as a resource-only mapping and as an ordinary DLL.
// Resource loads must never run TLS, DllMain, bind imports, or expose code.
#include "api.h"

#if defined(POISON)
typedef void (*Callback)(handle,u32,handle);
u32 _tls_index;
__attribute__((section(".tls"))) u32 initial[]={47};
static void on_tls(handle m,u32 reason,handle reserved) { ExitProcess(90); }
static Callback callbacks[]={on_tls,0};
const struct {
    u32 *begin,*end,*index;
    Callback* callbacks;
    u32 zero,alignment;
} _tls_used={initial,initial+1,&_tls_index,callbacks,0,0x00300000};
IMPORT u32 never_import(void);
EXPORT u32 marker(void) { return never_import(); }
int DllMain(handle m,u32 reason,handle reserved) { ExitProcess(91); }
#elif defined(ORDINARY)
static u32 attaches;
EXPORT u32 marker(void) { return attaches; }
int DllMain(handle m,u32 reason,handle reserved) {
    if (reason==1) ++attaches;
    return 1;
}
#else
IMPORT handle LoadLibraryExW(const u16*,handle,u32);
IMPORT handle LoadLibraryExA(const char*,handle,u32);
IMPORT u32 GetModuleFileNameW(handle,u16*,u32);
IMPORT handle FindResourceW(handle,const u16*,const u16*);
IMPORT handle LoadResource(handle,handle);
IMPORT u32 SizeofResource(handle,handle);
IMPORT void* LockResource(handle);
IMPORT int LoadStringW(handle,u32,u16*,int);
typedef struct {
    u64 base,allocation;
    u32 allocation_protection,partition;
    u64 size;
    u32 state,protection,type,padding;
} region;
IMPORT u64 VirtualQuery(const void*,region*,u64);

enum { DATA=2, IMAGE=32, EXCLUSIVE=64 };
#define ID(n) ((const u16*)(u64)(n))

static int verify(handle module,u32 tag,u32 marker) {
    if (!module || ((u64)module&3)!=tag) return 1;
    const u8* base=(const u8*)((u64)module&~3ull);
    u16 name[32];
    if (GetModuleFileNameW(module,name,32) || GetProcAddress(module,"marker")) return 2;
    handle descriptor=FindResourceW(module,ID(42),ID(10));
    if (!descriptor || SizeofResource(module,descriptor)!=4) return 3;
    const u32* data=LockResource(LoadResource(module,descriptor));
    if (!data || *data!=marker) return 4;
    // Independently locate the resource by its data-entry RVA. In a raw
    // file it must point inside the file extent of its original section.
    if (*(const u16*)base!=0x5a4d) return 5;
    const u8* nt=base+*(const u32*)(base+60);
    u32 count=*(const u16*)(nt+6);
    const u8* section=nt+24+*(const u16*)(nt+20);
    const u32 rva=*(const u32*)descriptor;
    u32 offset=0;
    for (u32 i=0;i<count;++i,section+=40) {
        const u32 delta=rva-*(const u32*)(section+12);
        if (delta<*(const u32*)(section+16)) offset=*(const u32*)(section+20)+delta;
    }
    if (!offset || offset==rva || (const u8*)data!=base+(tag==1?offset:rva)) return 6;
    const u16* ptr=0;
    if (LoadStringW(module,33,(u16*)&ptr,0)!=3 || !ptr || ptr[0]!='S' || ptr[2]!=0x03a9) return 7;
    region info;
    if (VirtualQuery(data,&info,sizeof(info))!=sizeof(info) || info.state!=0x1000 ||
        info.allocation!=(u64)base || info.protection!=PAGE_READONLY ||
        info.type!=(tag==1?0x40000:0x1000000)) return 8;
    u32 old=0x5bad5bad;
    if (VirtualProtect((void*)data,4,PAGE_EXECUTE_READ,&old) || GetLastError()!=5 ||
        VirtualProtect((void*)data,4,PAGE_READWRITE,&old) || GetLastError()!=5 ||
        old!=0x5bad5bad || VirtualFree((void*)base,0,MEM_RELEASE)) return 9;
    if (FreeLibrary((void*)base) || FreeLibrary((void*)((u64)module^3)) ||
        GetLastError()!=6 || LockResource((handle)data)!=data) return 10;
    return 0;
}

static int sharing(u32 mode,int blocked) {
    handle h=LoadLibraryExW(W("Words"),0,mode);
    if (!h) return 0;
    const u16* path=W("C:\\app\\words.dll");
    handle file=CreateFileW(path,0x40000000,7,0,3,0,0);
    if (blocked) {
        if (file!=(handle)-1 || GetLastError()!=32) return 0;
    } else if (file==(handle)-1 || !CloseHandle(file)) return 0;
    file=CreateFileW(path,0x80000000,7,0,3,0,0);
    if (file==(handle)-1 || !CloseHandle(file) || !FreeLibrary(h)) return 0;
    file=CreateFileW(path,0x40000000,7,0,3,0,0);
    return file!=(handle)-1 && CloseHandle(file);
}

u32 entry(void) {
    handle a=LoadLibraryExW(W("WORDS.DLL"),0,DATA);
    if (!a) return 1;
    handle b=LoadLibraryExA("words.dll",0,DATA);
    if (!b || a==b || GetModuleHandleW(W("words"))) return 2;
    int err=verify(a,1,0x76543210);
    if (err) return 10+err;
    handle ia=FindResourceW(a,ID(42),ID(10)),ib=FindResourceW(b,ID(42),ID(10));
    handle bytes=LoadResource(a,ia);
    if (!ia || !ib || ia==ib || LoadResource(b,ia) || SizeofResource(a,ib) ||
        !FreeLibrary(a) || FreeLibrary(a) || GetLastError()!=6 ||
        LockResource(bytes) || LoadResource(a,ia) || FindResourceW(a,ID(42),ID(10))) return 3;
    region info;
    if (VirtualQuery(bytes,&info,sizeof(info))!=sizeof(info) || info.state!=0x10000) return 4;
    if (verify(b,1,0x76543210) || !FreeLibrary(b)) return 5;
    static const u32 modes[]={IMAGE,EXCLUSIVE,DATA|IMAGE,EXCLUSIVE|IMAGE,DATA|0x200};
    for (u32 i=0;i<sizeof(modes)/4;++i) {
        handle h=LoadLibraryExW(W("words.dll"),0,modes[i]);
        err=verify(h,modes[i]&IMAGE ? 2 : 1,0x76543210);
        if (err) return 20+err;
        if (!FreeLibrary(h) || GetModuleHandleW(W("words.dll"))) return 6;
    }
    if (!sharing(DATA,0) || !sharing(EXCLUSIVE,1) || !sharing(IMAGE,1)) return 7;
    handle x86=LoadLibraryExW(W("legacy.dll"),0,DATA);
    handle exe=LoadLibraryExA("other.exe",0,IMAGE);
    if (verify(x86,1,0x76543210) || verify(exe,2,0x76543210) ||
        !FreeLibrary(x86) || !FreeLibrary(exe)) return 8;
    handle local=LoadLibraryW(W("plain.dll"));
    handle regular=LoadLibraryExA("PLAIN",0,EXCLUSIVE);
    u32 (*marker)(void)=(u32(*)(void))GetProcAddress(local,"marker");
    if (!local || regular!=local || !marker || marker()!=1 || !FreeLibrary(regular) ||
        GetModuleHandleW(W("plain.dll"))!=local) return 31;
    handle other=LoadLibraryExW(W("C:\\資料\\Plain.dll"),0,DATA);
    if (verify(other,1,0x2468ace0) || !FreeLibrary(other) || !FreeLibrary(local) ||
        GetModuleHandleW(W("plain.dll"))) return 32;
    if (LoadLibraryExA("words.dll",(handle)1,DATA) || GetLastError()!=87 ||
        LoadLibraryExA("words.dll",0,DATA|0x80000000) || GetLastError()!=87 ||
        LoadLibraryExA("unknown.dll",0,IMAGE) || GetLastError()!=126 ||
        LoadLibraryExA("linked.dll",0,DATA)) return 33;
    static const char* const damaged[]={"short.dll","overlap.dll","outside.dll","extent.dll"};
    for (u32 i=0;i<sizeof(damaged)/sizeof(damaged[0]);++i)
        if (LoadLibraryExA(damaged[i],0,DATA) || GetLastError()!=193 ||
            LoadLibraryExA(damaged[i],0,IMAGE) || GetLastError()!=193) return 34;
    return PRINT("isolated data and image resources verified\n") ? 0 : 35;
}
#endif
