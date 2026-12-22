#include "api.h"

typedef u64 (*wndproc)(handle,u32,u64,u64);
typedef struct {
    u32 size,style;
    wndproc proc;
    int class_extra,window_extra;
    handle instance,icon,cursor,background;
    const void *menu,*name;
    handle small_icon;
} class_ex;
typedef struct {
    u32 style;
    wndproc proc;
    int class_extra,window_extra;
    handle instance,icon,cursor,background;
    const void *menu,*name;
} class_legacy;
typedef struct {
    handle param,instance,menu,parent;
    int h,w,y,x;
    u32 style;
    const void *title,*name;
    u32 extended;
} create;
_Static_assert(sizeof(class_ex)==80 && sizeof(class_legacy)==72 && sizeof(create)==80,"Win64 classes");
IMPORT u16 RegisterClassExW(const class_ex*);
IMPORT u16 RegisterClassExA(const class_ex*);
IMPORT u16 RegisterClassW(const class_legacy*);
IMPORT u16 RegisterClassA(const class_legacy*);
IMPORT int UnregisterClassW(const void*,handle);
IMPORT int UnregisterClassA(const void*,handle);
IMPORT int GetClassInfoW(handle,const void*,class_legacy*);
IMPORT int GetClassInfoA(handle,const void*,class_legacy*);
IMPORT int GetClassInfoExW(handle,const void*,class_ex*);
IMPORT int GetClassInfoExA(handle,const void*,class_ex*);
IMPORT int GetClassNameW(handle,u16*,int);
IMPORT int GetClassNameA(handle,char*,int);
IMPORT int SetWindowTextW(handle,const u16*);
IMPORT int GetWindowTextW(handle,u16*,int);
IMPORT u64 GetClassLongPtrW(handle,int);
IMPORT u64 GetClassLongPtrA(handle,int);
IMPORT u64 SetClassLongPtrW(handle,int,u64);
IMPORT u32 GetClassLongW(handle,int);
IMPORT u32 SetClassLongW(handle,int,u32);
IMPORT u16 GetClassWord(handle,int);
IMPORT u16 SetClassWord(handle,int,u16);
IMPORT u64 GetWindowLongPtrW(handle,int);
IMPORT u64 SetWindowLongPtrW(handle,int,u64);
IMPORT handle CreateWindowExW(u32,const void*,const u16*,u32,int,int,int,int,handle,handle,handle,handle);
IMPORT handle CreateWindowExA(u32,const void*,const char*,u32,int,int,int,int,handle,handle,handle,handle);
IMPORT int IsWindowUnicode(handle);
IMPORT int DestroyWindow(handle);
IMPORT u64 DefWindowProcW(handle,u32,u64,u64);
IMPORT u64 DefWindowProcA(handle,u32,u64,u64);
IMPORT u64 CallWindowProcW(wndproc,handle,u32,u64,u64);
IMPORT u64 SendMessageW(handle,u32,u64,u64);

enum { CHECK=0x8017, ATOM=-32, PROC=-24, STYLE=-26, ICON=-14, SMALL=-34,
       INSTANCE=-16, CLASS_BYTES=-20, WINDOW_BYTES=-18, GLOBAL=0x4000 };
#define ID(atom) ((const void*)(u64)(atom))
static handle app,other,gate,watch;
static u16 atom;
static class_ex cls,query;
static class_legacy race_class;
static u16 mutable_name[]=L"Alpha Ω";
static char mutable_menu[]="Guest Menu";
static int starts,ends,failed,ansi;
static int same(const u16* a,const u16* b) {
    if (!a || !b) return 0;
    while (*a==*b) { if (!*a) return 1; ++a; ++b; }
    return 0;
}
static int narrow(const char* a,const char* b) {
    if (!a || !b) return 0;
    while (*a==*b) { if (!*a) return 1; ++a; ++b; }
    return 0;
}

static u64 first(handle hwnd,u32 msg,u64 w,u64 l) {
    if (msg==CHECK) return 0x1122;
    if (atom && (msg==0x81 || msg==0x82) && GetClassWord(hwnd,ATOM)==atom) {
        if (msg==0x81) ++starts; else ++ends;
        if (UnregisterClassW(ID(atom),app) || GetLastError()!=1412) ++failed;
    }
    return DefWindowProcW(hwnd,msg,w,l);
}
static u64 second(handle h,u32 msg,u64 w,u64 l) {
    if (msg==CHECK) return 0x3344;
    return DefWindowProcW(h,msg,w,l);
}
static u64 proc_a(handle h,u32 msg,u64 w,u64 l) {
    if (msg==0x81 || msg==1) {
        const create* data=(const create*)l;
        if (!narrow(data->title,"ANSI α") || !narrow(data->name,"Byte Class")) ++failed;
        ++ansi;
    }
    return DefWindowProcA(h,msg,w,l);
}

static handle make(const void* name,handle owner) {
    return CreateWindowExW(0,name,W("hidden"),0x80000000,0,0,32,24,0,0,owner,0);
}

static u32 lookup(void* unused) {
    (void)unused;
    for (int i=0;i<16;++i) {
        class_ex item;
        item.size=sizeof(item);
        if (!GetClassInfoExW(app,ID(atom),&item) || !same(item.name,W("Alpha Ω")) ||
            GetClassLongPtrW(watch,ATOM)!=atom || UnregisterClassW(ID(atom),app) ||
            GetLastError()!=1412) return 1;
    }
    return 0;
}
static u32 race(void* unused) {
    (void)unused;
    if (WaitForSingleObject(gate,5000)) return 3;
    if (RegisterClassW(&race_class)) return 1;
    return GetLastError()==1410 ? 2 : 4;
}

static int registration(void) {
    struct { class_legacy old; u64 guard; } info;
    info.guard=0xfedcba9876543210ull;
    if (GetClassInfoW(app,W("missing.class"),&info.old) || GetLastError()!=1411) return 1;
    if (!GetClassInfoW(0,W("bUtToN"),&info.old) || !info.old.proc ||
        info.guard!=0xfedcba9876543210ull) return 2;
    handle button=make(W("BUTTON"),app);
    if (!button || CallWindowProcW(info.old.proc,button,0x87,0,0)!=0x2020 ||
        !IsWindowUnicode(button) || !DestroyWindow(button)) return 3;
    cls.size=sizeof(cls);
    cls.style=3;
    cls.proc=first;
    cls.instance=app;
    cls.icon=(handle)0x1111;
    cls.small_icon=(handle)0x2222;
    cls.class_extra=16;
    cls.window_extra=8;
    cls.name=mutable_name;
    atom=RegisterClassExW(&cls);
    if (!atom || RegisterClassExW(&cls) || GetLastError()!=1410) return 4;
    mutable_name[0]='Z';
    if (!GetClassInfoW(app,W("aLpHa Ω"),&info.old) || info.old.style!=3 || info.old.proc!=first ||
        info.old.icon!=cls.icon || info.old.instance!=app || info.old.window_extra!=8 ||
        info.old.class_extra!=16 || !same(info.old.name,W("Alpha Ω")) ||
        info.guard!=0xfedcba9876543210ull) return 5;
    query.size=sizeof(query)-1; // Windows neither checks nor sets the size
    if (GetClassInfoExW(app,ID(atom),&query)!=atom || query.size!=sizeof(query)-1) return 6;
    if (GetClassInfoExW(app,ID(atom),0) || GetLastError()!=998) return 6;
    query.size=sizeof(query);
    if (!GetClassInfoExA(app,"ALPHA Ω",&query) || query.size!=sizeof(query) ||
        query.style!=3 || (u64)query.proc>>16!=0xffff || query.small_icon!=cls.small_icon ||
        !narrow(query.name,"Alpha Ω")) return 7;
    if (GetClassInfoExW(other,ID(atom),&query) || GetLastError()!=1411 ||
        UnregisterClassW(ID(atom),other) || GetLastError()!=1411) return 8;
    if (!GetClassInfoExW(app,ID(atom),&query) || !same(query.name,W("Alpha Ω")) ||
        query.small_icon!=cls.small_icon) return 9;
    return 0;
}

static int lifetimes(void) {
    handle h=make(ID(atom),app),k=make(W("Alpha Ω"),app);
    if (!h || !k || starts!=2 || failed || GetClassLongPtrW(h,ATOM)!=atom ||
        GetClassLongPtrA(k,ATOM)!=atom || GetClassLongPtrW(h,PROC)!=(u64)first ||
        GetClassLongPtrW(k,INSTANCE)!=(u64)app || GetClassLongPtrW(h,ICON)!=(u64)cls.icon ||
        GetClassLongPtrW(h,SMALL)!=(u64)cls.small_icon) return 10;
    if (GetClassLongW(h,CLASS_BYTES)!=16 || GetClassLongW(k,WINDOW_BYTES)!=8 ||
        GetClassLongPtrW(k,0) || SetClassLongPtrW(h,0,0x1234567887654321ull) ||
        GetClassLongPtrW(k,0)!=0x1234567887654321ull ||
        SetClassWord(k,2,0xaabb)!=0x8765 || GetClassLongW(h,0)!=0xaabb4321 ||
        SetWindowLongPtrW(h,0,55) || GetWindowLongPtrW(k,0) || GetWindowLongPtrW(h,0)!=55) return 11;
    if (SetClassLongPtrW(h,9,99) || GetLastError()!=1413 ||
        GetClassLongPtrW(k,-777) || GetLastError()!=1413) return 12;
    if (SetClassLongW(h,STYLE,0xb)!=3 || GetClassLongW(k,STYLE)!=0xb ||
        SetClassLongPtrW(k,PROC,(u64)second)!=(u64)first ||
        GetClassLongPtrW(h,PROC)!=(u64)second || SendMessageW(h,CHECK,0,0)!=0x1122) return 13;
    if (SetClassLongW(h,WINDOW_BYTES,16)!=8 ||
        SetWindowLongPtrW(h,8,7) || GetLastError()!=1413) return 14;
    handle fresh=make(ID(atom),app);
    if (!fresh || SendMessageW(fresh,CHECK,0,0)!=0x3344 ||
        SetWindowLongPtrW(fresh,8,42) || GetWindowLongPtrW(fresh,8)!=42) return 15;
    watch=k;
    handle job=CreateThread(0,0,lookup,0,0,0);
    u32 value=1;
    if (!job || WaitForSingleObject(job,5000) || !GetExitCodeThread(job,&value) ||
        value || !CloseHandle(job)) return 16;
    if (!DestroyWindow(h) || !DestroyWindow(fresh) || UnregisterClassW(ID(atom),app) ||
        GetLastError()!=1412 || !DestroyWindow(k) || ends!=2 || failed) return 17;
    if (GetClassLongW(h,STYLE) || GetLastError()!=1400 || !UnregisterClassW(ID(atom),app) ||
        GetClassInfoExW(app,ID(atom),&query) || GetLastError()!=1411 ||
        make(ID(atom),app) || GetLastError()!=1407) return 18;
    atom=0;
    return 0;
}

static int scopes(void) {
    class_legacy local={0,first,0,0,app,0,0,0,0,W("Shadow")};
    class_legacy global={GLOBAL,second,0,0,other,0,0,0,0,W("Shadow")};
    u16 one=RegisterClassW(&global);
    u16 two=RegisterClassW(&local);
    if (!one || !two || !GetClassInfoExW(app,W("Shadow"),&query) || query.proc!=first ||
        !GetClassInfoExW(other,W("Shadow"),&query) || query.proc!=second) return 19;
    handle h=make(ID(two),app);
    if (!h || !UnregisterClassW(ID(one),other) || SendMessageW(h,CHECK,0,0)!=0x1122 ||
        !DestroyWindow(h) || !UnregisterClassW(ID(two),app)) return 20;

    class_legacy bytes={0,proc_a,0,0,app,0,0,0,mutable_menu,"Byte Menu"};
    u16 a=RegisterClassA(&bytes);
    mutable_menu[0]='X';
    if (!a || !GetClassInfoExW(app,ID(a),&query) || !same(query.menu,W("Guest Menu")) ||
        !GetClassInfoA(app,"Byte Menu",&bytes) || !narrow(bytes.menu,"Guest Menu") ||
        !UnregisterClassA("Byte Menu",app)) return 21;
    cls.name="Byte Class";
    cls.proc=proc_a;
    cls.small_icon=0;
    if (!RegisterClassExA(&cls)) return 22;
    h=CreateWindowExA(0,"Byte Class","ANSI α",0x80000000,1,1,16,16,0,0,app,0);
    char text[24];
    u16 wide[24];
    if (!h || ansi!=2 || failed || IsWindowUnicode(h) || GetClassNameA(h,text,24)!=10 ||
        !narrow(text,"Byte Class") || GetClassNameW(h,wide,24)!=10 ||
        !same(wide,W("Byte Class"))) return 23;
    if (!SetWindowTextW(h,W("Text α")) || GetWindowTextW(h,wide,24)!=6 ||
        !same(wide,W("Text α")) || !DestroyWindow(h)) return 30;
    h=CreateWindowExW(0,W("Byte Class"),W("ANSI α"),0x80000000,1,1,16,16,0,0,app,0);
    if (!h || ansi!=4 || failed || IsWindowUnicode(h) || !DestroyWindow(h) ||
        !UnregisterClassW(W("Byte Class"),app)) return 31;
    return 0;
}

static int races(void) {
    race_class.name=W("Thread Race");
    race_class.instance=app;
    race_class.proc=first;
    gate=CreateEventW(0,1,0,0);
    handle t=CreateThread(0,0,race,0,0,0),u=CreateThread(0,0,race,0,0,0);
    u32 a=0,b=0;
    if (!gate || !t || !u || !SetEvent(gate) || WaitForSingleObject(t,5000) ||
        WaitForSingleObject(u,5000) || !GetExitCodeThread(t,&a) || !GetExitCodeThread(u,&b) ||
        !CloseHandle(t) || !CloseHandle(u) || !CloseHandle(gate)) return 24;
    if (!((a==1 && b==2) || (a==2 && b==1)) || !UnregisterClassW(race_class.name,app)) return 25;
    cls.proc=0;
    if (RegisterClassExW(&cls) || GetLastError()!=87) return 26;
    if (GetClassInfoW(0,W("Button"),(class_legacy*)1) || GetLastError()!=998) return 27;
    return 0;
}

u32 entry(void) {
    app=GetModuleHandleW(0);
    other=GetModuleHandleW(W("kernel32.dll"));
    if (!app || !other || app==other) return 28;
    int code=registration();
    if (!code) code=lifetimes();
    if (!code) code=scopes();
    if (!code) code=races();
    if (code) return code;
    return PRINT("GUI registered class lifetimes OK\n") ? 0 : 29;
}
