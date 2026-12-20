// Compare PSAPI and K32 exports against the unmodified PE header in memory.
#include "api.h"

typedef struct { handle base; u32 bytes; handle entry; } ModuleInfo;
_Static_assert(sizeof(ModuleInfo)==24,"Win64 MODULEINFO");
typedef int (*Processes)(u32*,u32,u32*);
typedef int (*Modules)(handle,handle*,u32,u32*);
typedef int (*ModulesEx)(handle,handle*,u32,u32*,u32);
typedef u32 (*TextA)(handle,handle,char*,u32);
typedef u32 (*TextW)(handle,handle,u16*,u32);
typedef int (*Info)(handle,handle,ModuleInfo*,u32);
typedef u32 (*Image)(handle,u16*,u32);
static handle (*OpenProcess)(u32,int,u32);
static u32 (*GetCurrentProcessId)(void);
static int (*QueryFullProcessImageNameW)(handle,u32,u16*,u32*);
#define CHECK(x) do { if (!(x)) return __LINE__; } while (0)
#define NAME(n) (legacy ? #n : "K32" #n)
#define LOAD(type,id,name) type id=(type)GetProcAddress(lib,NAME(name)); CHECK(id)
static int same(const u16* a,const u16* b) {
    while (*a && *a==*b) ++a,++b;
    return *a==*b;
}
static int ascii(const char* a,const char* b) {
    while (*a && *a==*b) ++a,++b;
    return *a==*b;
}

static u32 run(handle lib,int legacy,handle p,handle dll) {
    LOAD(Processes,processes,EnumProcesses);
    LOAD(Modules,modules,EnumProcessModules);
    LOAD(ModulesEx,modules_ex,EnumProcessModulesEx);
    LOAD(TextA,base_a,GetModuleBaseNameA);
    LOAD(TextW,base_w,GetModuleBaseNameW);
    LOAD(TextA,path_a,GetModuleFileNameExA);
    LOAD(TextW,path_w,GetModuleFileNameExW);
    LOAD(Info,info,GetModuleInformation);
    LOAD(Image,image,GetProcessImageFileNameW);
    const u32 pid=GetCurrentProcessId();
    handle self=GetModuleHandleW(0);
    u32 got=0, id[3]={0,0x76543210,0};
    CHECK(processes(id,0,&got) && !got && !id[0]);
    CHECK(processes(id,sizeof(id),&got) && got==4 && id[0]==pid && id[1]==0x76543210);
    handle list[16];
    list[1]=(handle)-1;
    CHECK(modules(p,list,8,&got) && got>=5*8 && got<=sizeof(list) && list[0]==self && list[1]==(handle)-1);
    const u32 full=got;
    CHECK(modules_ex(p,list,sizeof(list),&got,1) && !got && list[1]==(handle)-1);
    CHECK(modules_ex(p,list,sizeof(list),&got,2) && full==got);
    int seen=0;
    for (u32 n=0;n<got/8;++n) seen+=list[n]==dll;
    CHECK(seen==1);
    CHECK(modules_ex(p,0,0,&got,3) && got==full);
    CHECK(!modules_ex(p,0,0,&got,4) && GetLastError()==87);
    CHECK(!modules(p,list,sizeof(list),0));
    CHECK(!modules(0,list,sizeof(list),&got) && GetLastError()==6);
    ModuleInfo m;
    CHECK(!info(p,dll,&m,sizeof(m)-1) && GetLastError()==122);
    CHECK(info(p,dll,&m,sizeof(m)));
    const u8* nt=(const u8*)dll+*(const u32*)((const u8*)dll+60);
    CHECK(m.base==dll && m.bytes==*(const u32*)(nt+24+56));
    CHECK(m.entry==(const u8*)dll+*(const u32*)(nt+24+16));
    CHECK(info(p,0,&m,sizeof(m)) && m.base==self);
    CHECK(!info(p,(u8*)dll+512,&m,sizeof(m)));
    u16 w[300]; char a[300];
    CHECK(base_a(p,dll,a,300)==10 && ascii(a,"late64.dll"));
    CHECK(base_w(p,dll,w,300)==10 && same(w,W("late64.dll")));
    CHECK(path_a(p,dll,a,300)==13 && ascii(a,"C:\\late64.dll"));
    CHECK(path_w(p,dll,w,300)==13 && same(w,W("C:\\late64.dll")));
    w[4]=0x1234;
    CHECK(path_w(p,dll,w,4)==4 && same(w,W("C:\\")) && w[4]==0x1234);
    CHECK(base_w(p,0,w,300)==9 && same(w,W("psapi.exe")));
    CHECK(image(p,w,300) && same(w,W("\\Device\\HarddiskVolume1\\psapi.exe")));
    u32 n=300;
    CHECK(QueryFullProcessImageNameW(p,0,w,&n) && n==12 && same(w,W("C:\\psapi.exe")));
    handle limited=OpenProcess(0x1000,0,pid);
    CHECK(limited && path_w(limited,0,w,300)==12 && same(w,W("C:\\psapi.exe")));
    CHECK(!modules(limited,list,sizeof(list),&got) && GetLastError()==5);
    CHECK(!path_w(limited,dll,w,300) && GetLastError()==5);
    CHECK(!base_w(limited,0,w,300) && GetLastError()==5);
    CHECK(CloseHandle(limited));
    CHECK(!modules(limited,list,sizeof(list),&got) && GetLastError()==6);
    return 0;
}

u32 entry(void) {
    handle k=GetModuleHandleW(W("kernel32")), l=LoadLibraryW(W("psapi.dll"));
    CHECK(k && l && !GetProcAddress(k,"EnumProcessModules") && !GetProcAddress(l,"K32EnumProcessModules"));
    OpenProcess=(__typeof__(OpenProcess))GetProcAddress(k,"OpenProcess");
    GetCurrentProcessId=(__typeof__(GetCurrentProcessId))GetProcAddress(k,"GetCurrentProcessId");
    QueryFullProcessImageNameW=(__typeof__(QueryFullProcessImageNameW))GetProcAddress(k,"QueryFullProcessImageNameW");
    CHECK(OpenProcess && GetCurrentProcessId && QueryFullProcessImageNameW);
    handle dll=LoadLibraryW(W("late64.dll"));
    handle self=OpenProcess(0x410,0,GetCurrentProcessId());
    CHECK(self && dll);
    u32 rc=run(k,0,GetCurrentProcess(),dll);
    if (rc) return rc;
    rc=run(l,1,self,dll);
    if (rc) return rc;
    CHECK(FreeLibrary(dll));
    ModuleInfo info;
    Info query=(Info)GetProcAddress(l,"GetModuleInformation");
    CHECK(!query(self,dll,&info,sizeof(info)));
    CHECK(CloseHandle(self) && FreeLibrary(l));
    CHECK(PRINT("PSAPI names, handles, module extents and truncation OK\n"));
    return 0;
}
