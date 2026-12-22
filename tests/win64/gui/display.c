// Freestanding Win64 PE. Only the runner supplies the entry tag. Refuse to
// move a pointer or set a mode unless the adapter is our virtual one.
#include "api.h"

typedef struct { int x,y; } point;
typedef struct { int left,top,right,bottom; } rect;
typedef struct { u32 size,flags; handle cursor; point position; } cursor_info;
typedef struct { handle window; u32 id; u64 w,l; u32 time; point pos; u32 reserved; } message;
typedef u64 (*wndproc)(handle,u32,u64,u64);
typedef struct {
    u32 style;
    wndproc proc;
    int class_extra,window_extra;
    handle instance,icon,cursor,background;
    const u16 *menu_name,*class_name;
} window_class;

// Spell out the two public layouts. The five 16-bit printer fields before
// dmFormName are present even when the display arm of the union is in use.
#define RECORDS(ch,suffix) \
    typedef struct { u32 cb; ch name[32],label[128]; u32 state; ch id[128],key[128]; } device_##suffix; \
    typedef struct { u32 cb; rect screen,work; u32 flags; ch name[32]; } monitor_##suffix; \
    typedef struct { \
        ch name[32]; u16 spec,driver,size,extra; u32 fields; point position; \
        u32 rotation,output; u16 printer[5]; ch form[32]; u16 dpi; \
        u32 depth,width,height,flags,frequency,tail[8]; \
    } mode_##suffix
RECORDS(char,a);
RECORDS(u16,w);
_Static_assert(sizeof(device_a)==424 && sizeof(device_w)==840 && sizeof(mode_a)==156 &&
               sizeof(mode_w)==220 && sizeof(monitor_a)==72 && sizeof(monitor_w)==104 &&
               sizeof(cursor_info)==24 && sizeof(message)==48 && sizeof(window_class)==72,
               "Win64 USER32 records");
_Static_assert(__builtin_offsetof(device_a,state)==164 && __builtin_offsetof(device_w,state)==324 &&
               __builtin_offsetof(mode_a,size)==36 && __builtin_offsetof(mode_w,size)==68 &&
               __builtin_offsetof(mode_a,depth)==104 && __builtin_offsetof(mode_w,depth)==168,
               "Win64 display field offsets");

IMPORT int EnumDisplayDevicesA(const char*,u32,device_a*,u32);
IMPORT int EnumDisplayDevicesW(const u16*,u32,device_w*,u32);
IMPORT int EnumDisplaySettingsA(const char*,u32,mode_a*);
IMPORT int EnumDisplaySettingsW(const u16*,u32,mode_w*);
IMPORT int EnumDisplaySettingsExA(const char*,u32,mode_a*,u32);
IMPORT int EnumDisplaySettingsExW(const u16*,u32,mode_w*,u32);
IMPORT int ChangeDisplaySettingsA(const mode_a*,u32);
IMPORT int ChangeDisplaySettingsW(const mode_w*,u32);
IMPORT int ChangeDisplaySettingsExA(const char*,const mode_a*,handle,u32,void*);
IMPORT int ChangeDisplaySettingsExW(const u16*,const mode_w*,handle,u32,void*);
IMPORT int IsProcessDPIAware(void);
IMPORT int SetProcessDPIAware(void);
IMPORT int SetProcessDpiAwarenessContext(handle);
IMPORT handle GetThreadDpiAwarenessContext(void);
IMPORT handle SetThreadDpiAwarenessContext(handle);
IMPORT handle GetWindowDpiAwarenessContext(handle);
IMPORT int GetAwarenessFromDpiAwarenessContext(handle);
IMPORT int AreDpiAwarenessContextsEqual(handle,handle);
IMPORT int IsValidDpiAwarenessContext(handle);
IMPORT u32 GetDpiForSystem(void);
IMPORT u32 GetDpiForWindow(handle);
IMPORT int GetSystemMetrics(int);
IMPORT int GetSystemMetricsForDpi(int,u32);
IMPORT int AdjustWindowRectExForDpi(rect*,u32,int,u32,u32);
IMPORT int SystemParametersInfoA(u32,u32,void*,u32);
IMPORT int GetMonitorInfoA(handle,monitor_a*);
IMPORT int GetMonitorInfoW(handle,monitor_w*);
IMPORT handle MonitorFromWindow(handle,u32);
IMPORT handle MonitorFromPoint(point,u32);
IMPORT handle MonitorFromRect(const rect*,u32);
IMPORT int EnumDisplayMonitors(handle,const rect*,int (*)(handle,handle,rect*,u64),u64);
IMPORT handle GetDesktopWindow(void);
IMPORT handle GetParent(handle);
IMPORT int IsWindow(handle);
IMPORT int IsWindowVisible(handle);
IMPORT int GetClientRect(handle,rect*);
IMPORT int GetWindowRect(handle,rect*);
IMPORT int ClientToScreen(handle,point*);
IMPORT int ScreenToClient(handle,point*);
IMPORT int MapWindowPoints(handle,handle,point*,u32);
IMPORT handle GetDC(handle);
IMPORT handle GetWindowDC(handle);
IMPORT int ReleaseDC(handle,handle);
IMPORT int GetDeviceCaps(handle,int);
IMPORT int GetClipBox(handle,rect*);
IMPORT int IntersectClipRect(handle,int,int,int,int);
IMPORT int SaveDC(handle);
IMPORT int RestoreDC(handle,int);
IMPORT u32 SetPixel(handle,int,int,u32);
IMPORT u32 GetPixel(handle,int,int);
IMPORT handle LoadCursorW(handle,const u16*);
IMPORT handle SetCursor(handle);
IMPORT handle GetCursor(void);
IMPORT int ShowCursor(int);
IMPORT int GetCursorInfo(cursor_info*);
IMPORT int SetCursorPos(int,int);
IMPORT int GetCursorPos(point*);
IMPORT int SetPhysicalCursorPos(int,int);
IMPORT int GetPhysicalCursorPos(point*);
IMPORT int ClipCursor(const rect*);
IMPORT int GetClipCursor(rect*);
IMPORT int PeekMessageW(message*,handle,u32,u32,u32);
IMPORT u32 GetMessagePos(void);
IMPORT handle SetCapture(handle);
IMPORT int ReleaseCapture(void);
IMPORT u16 RegisterClassW(const window_class*);
IMPORT int UnregisterClassW(const u16*,handle);
IMPORT handle CreateWindowExW(u32,const u16*,const u16*,u32,int,int,int,int,handle,handle,handle,handle);
IMPORT int DestroyWindow(handle);
IMPORT u64 DefWindowProcW(handle,u32,u64,u64);

#define CHECK(test) do { if (!(test)) ExitProcess(__LINE__); } while (0)
#define EMIT(value) CHECK(print_text((const char*)&(value),sizeof(value)))
#define ADAPTER "\\\\.\\DISPLAY1"
#define UPDATE 1u
#define TEST 2u
#define FULLSCREEN 4u
#define GLOBAL 8u
#define NORESET 0x10000000u
#define RESET 0x40000000u
enum { BADMODE=-2, NOTUPDATED=-3, BADFLAGS=-4, BADPARAM=-5 };
enum { POSITION=32, ROTATION=128, DEPTH=0x40000, WIDTH=0x80000, HEIGHT=0x100000,
       FLAGS=0x200000, FREQUENCY=0x400000, FIXEDOUTPUT=0x20000000 };
static device_a da;
static device_w dw;
static mode_a a;
static mode_w w;
static handle desktop,monitor,dc,frame,child;
static u32 visits,notifications;
static window_class cls;

static int at(point p,int x,int y) { return p.x==x && p.y==y; }
static int box(rect r,int l,int t,int right,int b) {
    return r.left==l && r.top==t && r.right==right && r.bottom==b;
}

static void identify(void) {
    static const char label[]="Transmute Metal";
    da.cb=sizeof(da);
    dw.cb=sizeof(dw);
    CHECK(EnumDisplayDevicesA(0,0,&da,0) && EnumDisplayDevicesW(0,0,&dw,0));
    for (u32 i=0;i<sizeof(label);++i) CHECK(da.label[i]==label[i] && dw.label[i]==(u16)label[i]);
    CHECK(da.state==5 && dw.state==5);
}

static void devices(void) {
    EMIT(da);
    EMIT(dw);
    CHECK(!EnumDisplayDevicesW(0,1,&dw,0) && !EnumDisplayDevicesA(0,(u32)-1,&da,0));
    CHECK(!EnumDisplayDevicesW(W("\\\\.\\DISPLAY2"),0,&dw,0) && !EnumDisplayDevicesA("",0,&da,0));
    CHECK(!EnumDisplayDevicesA(0,0,0,0) && !EnumDisplayDevicesW(0,0,&dw,2));
    da.cb--;
    CHECK(!EnumDisplayDevicesA(0,0,&da,0) && da.cb==423 && da.state==5);
    da.cb++;
    // The device name can alias the record being replaced.
    CHECK(EnumDisplayDevicesA(da.name,0,&da,0) && EnumDisplayDevicesW(dw.name,0,&dw,0));
    EMIT(da);
    EMIT(dw);
    CHECK(!EnumDisplayDevicesW(dw.name,0,&dw,0) && !EnumDisplayDevicesA(ADAPTER,1,&da,0));
    CHECK(EnumDisplayDevicesA("\\\\.\\display1",0,&da,1) && EnumDisplayDevicesW(W("\\\\.\\Display1"),0,&dw,1));
    EMIT(da);
    EMIT(dw);
}

static void modes(void) {
    a.size=sizeof(a);
    w.size=sizeof(w);
    for (u32 i=0;i<8;++i) {
        a.extra=w.extra=8; // No private data is returned by this adapter.
        CHECK(EnumDisplaySettingsA(0,i,&a) && EnumDisplaySettingsExW(W("\\\\.\\display1"),i,&w,6));
        CHECK(a.width==w.width && a.height==w.height && a.depth==32 && !a.extra && !w.extra);
        EMIT(a);
        EMIT(w);
        CHECK(!ChangeDisplaySettingsExA(ADAPTER,&a,0,TEST,0) && !ChangeDisplaySettingsW(&w,TEST));
    }
    CHECK(!EnumDisplaySettingsW(0,8,&w) && !EnumDisplaySettingsExA(ADAPTER,(u32)-3,&a,0));
    CHECK(!EnumDisplaySettingsExW(0,0,&w,1) && !EnumDisplaySettingsExA(0,0,&a,8));
    CHECK(!EnumDisplaySettingsW(W("\\\\.\\DISPLAY10"),0,&w) && !EnumDisplaySettingsA("DISPLAY1",0,&a));
    CHECK(!EnumDisplaySettingsW(0,0,0) && a.width==640 && w.height==480);
    w.size=219;
    a.size=0;
    CHECK(!EnumDisplaySettingsW(0,0,&w) && !EnumDisplaySettingsA(0,0,&a));
    CHECK(w.size==219 && w.height==480 && !a.size && a.width==640);
    // Previous public versions end at dmDisplayFrequency or dmReserved2.
    a.size=124;
    w.size=212;
    a.tail[0]=w.tail[6]=0xcafef00d;
    CHECK(EnumDisplaySettingsExA(ADAPTER,0,&a,2) && EnumDisplaySettingsExW(0,0,&w,4));
    CHECK(a.tail[0]==0xcafef00d && w.tail[6]==0xcafef00d);
    CHECK(!ChangeDisplaySettingsA(&a,TEST) && !ChangeDisplaySettingsW(&w,TEST));
    EMIT(a);
    EMIT(w);
    a.size=sizeof(a);
    w.size=sizeof(w);
}

static void failures(void) {
    CHECK(EnumDisplaySettingsW(0,0,&w));
    CHECK(ChangeDisplaySettingsExA("other",0,0,0,0)==BADPARAM);
    CHECK(ChangeDisplaySettingsExW(0,&w,(handle)1,TEST,0)==BADPARAM);
    CHECK(ChangeDisplaySettingsExA(ADAPTER,0,0,0,(void*)1)==BADPARAM);
    CHECK(ChangeDisplaySettingsW(&w,0x100)==BADFLAGS && ChangeDisplaySettingsA(0,NORESET)==BADFLAGS);
    CHECK(ChangeDisplaySettingsExW(0,&w,0,GLOBAL,0)==BADFLAGS);
    CHECK(ChangeDisplaySettingsW(&w,RESET|NORESET|UPDATE)==BADFLAGS);
    w.size=1;
    CHECK(ChangeDisplaySettingsW(&w,TEST)==BADPARAM);
    w.size=sizeof(w);
    w.extra=1;
    CHECK(ChangeDisplaySettingsW(&w,TEST)==BADPARAM);
    w.extra=0;
    w.fields=0;
    CHECK(ChangeDisplaySettingsW(&w,0)==BADPARAM);
    w.fields=0x1;
    CHECK(ChangeDisplaySettingsW(&w,0)==BADPARAM);
    w.fields=WIDTH|HEIGHT;
    w.width=1234;
    w.height=567;
    CHECK(ChangeDisplaySettingsW(&w,UPDATE)==BADMODE && ChangeDisplaySettingsW(&w,TEST)==BADMODE);
    w.width=w.height=0;
    CHECK(ChangeDisplaySettingsW(&w,0)==BADMODE);
    w.fields=DEPTH;
    w.depth=16;
    CHECK(ChangeDisplaySettingsW(&w,0)==BADMODE);
    w.fields=FLAGS;
    w.flags=2;
    CHECK(ChangeDisplaySettingsW(&w,TEST)==BADMODE);
    w.fields=ROTATION;
    w.rotation=1;
    CHECK(ChangeDisplaySettingsW(&w,0)==BADMODE);
    w.fields=POSITION;
    w.position.x=-400;
    CHECK(ChangeDisplaySettingsW(&w,0)==BADMODE);
    w.fields=FIXEDOUTPUT;
    w.output=2;
    CHECK(ChangeDisplaySettingsW(&w,0)==BADMODE);
    w.fields=FREQUENCY;
    w.frequency=144;
    CHECK(ChangeDisplaySettingsW(&w,0)==BADMODE);
    w.frequency=0;
    CHECK(!ChangeDisplaySettingsW(&w,TEST));
    w.frequency=1;
    CHECK(!ChangeDisplaySettingsW(&w,TEST));

    // Crossing into an inaccessible page must leave the writable prefix
    // intact. A size probe alone cannot validate a whole DEVMODE.
    u8 *pages=VirtualAlloc(0,8192,MEM_RESERVE|MEM_COMMIT,PAGE_READWRITE);
    u32 old;
    CHECK(pages && VirtualProtect(pages+4096,4096,1,&old));
    mode_w *split=(mode_w*)(pages+4096-100);
    split->size=sizeof(*split);
    split->name[0]=0x1234;
    CHECK(!EnumDisplaySettingsW(0,0,split) && GetLastError()==998 && split->name[0]==0x1234);
    CHECK(ChangeDisplaySettingsW(split,UPDATE)==BADPARAM && split->name[0]==0x1234);
    CHECK(!EnumDisplayDevicesW((const u16*)(pages+4096),0,&dw,0) && GetLastError()==998);
    CHECK(!GetCursorPos((point*)(pages+4092)) && GetLastError()==998);
    CHECK(!ClipCursor((const rect*)(pages+4092)) && GetLastError()==998);
    CHECK(VirtualFree(pages,0,MEM_RELEASE));
}

static int visit(handle h,handle screen,rect *bounds,u64 tag) {
    CHECK(h==monitor && !screen && tag==0x1234567887654321ull);
    CHECK(box(*bounds,0,0,GetSystemMetrics(0),GetSystemMetrics(1)));
    ++visits;
    return 1;
}

static void snapshot(int width,int height,int saved_width,int saved_height) {
    monitor_a ma;
    monitor_w mw;
    rect r;
    a.size=sizeof(a);
    w.size=sizeof(w);
    ma.cb=sizeof(ma);
    mw.cb=sizeof(mw);
    CHECK(EnumDisplaySettingsExA(ADAPTER,(u32)-1,&a,0) && EnumDisplaySettingsW(0,(u32)-2,&w));
    CHECK(a.width==(u32)width && a.height==(u32)height);
    CHECK(w.width==(u32)saved_width && w.height==(u32)saved_height);
    CHECK(GetSystemMetrics(0)==width && GetSystemMetrics(1)==height && GetSystemMetrics(78)==width &&
          GetSystemMetrics(79)==height && GetSystemMetrics(80)==1 && GetSystemMetricsForDpi(0,192)==width);
    CHECK(GetWindowRect(desktop,&r) && box(r,0,0,width,height));
    CHECK(GetClientRect(desktop,&r) && box(r,0,0,width,height));
    CHECK(SystemParametersInfoA(0x30,0,&r,0) && box(r,0,0,width,height-40));
    CHECK(GetMonitorInfoA(monitor,&ma) && GetMonitorInfoW(monitor,&mw));
    CHECK(MonitorFromPoint((point){width-1,height-1},0)==monitor && !MonitorFromPoint((point){width,height-1},0));
    r=(rect){width-1,0,width+1,1};
    CHECK(MonitorFromRect(&r,0)==monitor);
    ++r.left;
    CHECK(!MonitorFromRect(&r,0) && MonitorFromRect(&r,2)==monitor);
    visits=0;
    CHECK(EnumDisplayMonitors(0,0,visit,0x1234567887654321ull) && visits==1);
    CHECK(GetDeviceCaps(dc,8)==width && GetDeviceCaps(dc,10)==height && GetDeviceCaps(dc,118)==width &&
          GetDeviceCaps(dc,117)==height && GetDeviceCaps(dc,12)==32 && GetDeviceCaps(dc,116)==60);
    CHECK(GetClipBox(dc,&r)==2 && box(r,0,0,width,height));
    CHECK(SetPixel(dc,width-1,height-1,0x357911)==0x357911 && GetPixel(dc,width,height-1)==0xffffffff);
    CHECK(GetClipCursor(&r) && box(r,0,0,width,height));
    EMIT(a);
    EMIT(w);
    EMIT(ma);
    EMIT(mw);
}

static void dpi(void) {
    CHECK(!IsProcessDPIAware() && GetDpiForSystem()==96);
    CHECK(GetThreadDpiAwarenessContext()==(handle)0x6010 && !IsValidDpiAwarenessContext(0));
    CHECK(!SetProcessDpiAwarenessContext((handle)-6) && GetLastError()==87);
    CHECK(SetProcessDPIAware() && IsProcessDPIAware());
    CHECK(!SetProcessDpiAwarenessContext((handle)-3) && GetLastError()==5);
    CHECK(GetThreadDpiAwarenessContext()==(handle)0x6011 && IsValidDpiAwarenessContext((handle)-5));
    CHECK(GetAwarenessFromDpiAwarenessContext((handle)-5)==0 && GetAwarenessFromDpiAwarenessContext((handle)-2)==1);
    CHECK(GetAwarenessFromDpiAwarenessContext((handle)-4)==2 && GetAwarenessFromDpiAwarenessContext(0)==-1);
    CHECK(!AreDpiAwarenessContextsEqual((handle)-3,(handle)-4) &&
          AreDpiAwarenessContextsEqual((handle)-4,(handle)-4));
    CHECK(!SetThreadDpiAwarenessContext(0) && GetThreadDpiAwarenessContext()==(handle)0x6011);
    CHECK(GetSystemMetricsForDpi(11,144)==48 && GetSystemMetricsForDpi(12,192)==64);
    rect r={0,0,100,80};
    CHECK(AdjustWindowRectExForDpi(&r,0x40000,0,0,192) && box(r,-16,-16,116,96));
    CHECK(!AdjustWindowRectExForDpi(&r,0x40000,0,0,0) && box(r,-16,-16,116,96));
}

static void open_desktop(void) {
    desktop=GetDesktopWindow();
    CHECK(desktop && desktop==GetDesktopWindow() && IsWindow(desktop) && IsWindowVisible(desktop));
    CHECK(!GetParent(desktop) && !DestroyWindow(desktop) && IsWindow(desktop));
    CHECK(GetDpiForWindow(desktop)==96 && !GetDpiForWindow((handle)0x777777));
    monitor=MonitorFromWindow(desktop,0);
    CHECK(monitor && monitor==MonitorFromPoint((point){0,0},0));
    point p={17,23};
    CHECK(ClientToScreen(desktop,&p) && ScreenToClient(desktop,&p) && at(p,17,23));
    dc=GetDC(desktop);
    handle alias=GetWindowDC(desktop);
    CHECK(dc && alias && dc!=alias && SetPixel(dc,7,9,0x887766)==0x887766);
    CHECK(GetPixel(alias,7,9)==0x887766 && ReleaseDC(desktop,alias));
}

static void cursor_state(handle expected,u32 flags,int x,int y) {
    cursor_info info;
    info.size=sizeof(info);
    CHECK(GetCursorInfo(&info) && info.flags==flags && info.cursor==expected && at(info.position,x,y));
    CHECK(GetCursor()==expected);
    // The numeric handle depends on earlier GUI allocations.
    info.cursor=expected ? (handle)1 : 0;
    EMIT(info);
}

static void cursor(void) {
    point p;
    rect r,limit={10,20,40,60},invalid={40,60,10,20};
    cursor_info bad={23,0xbaad};
    CHECK(!GetCursorInfo(&bad) && bad.flags==0xbaad && !GetCursorInfo(0));
    CHECK(!GetClipCursor(0) && !GetCursorPos(0) && !GetPhysicalCursorPos(0));
    CHECK(GetCursorPos(&p) && at(p,0,0));
    handle arrow=LoadCursorW(0,(const u16*)32512);
    CHECK(arrow && !SetCursor(arrow));
    CHECK(SetCursorPos(0x7fffffff,-1) && GetPhysicalCursorPos(&p) && at(p,1919,0));
    cursor_state(arrow,1,1919,0);
    CHECK(ClipCursor(&limit) && GetCursorPos(&p) && at(p,39,20));
    CHECK(!ClipCursor(&invalid) && GetLastError()==87 && GetClipCursor(&r) && box(r,10,20,40,60));
    CHECK(SetPhysicalCursorPos(-1,500) && GetCursorPos(&p) && at(p,10,59));
    CHECK(ShowCursor(0)==-1 && ShowCursor(0)==-2 && ShowCursor(1)==-1);
    cursor_state(arrow,0,10,59);
    CHECK(ShowCursor(1)==0 && SetCursorPos(25,27));
    cursor_state(arrow,1,25,27);
    r=(rect){-10,-20,1,1};
    CHECK(ClipCursor(&r) && GetClipCursor(&r) && box(r,0,0,1,1));
    CHECK(SetCursor(0)==arrow && ClipCursor(0));
    cursor_state(0,0,0,0);
}

static u64 proc(handle h,u32 id,u64 first,u64 second) {
    if (id==0x7e) { // WM_DISPLAYCHANGE, re-enter USER32 while the mode is live.
        CHECK(h==frame && first==32 && (int)(second&0xffff)==GetSystemMetrics(0));
        CHECK((int)(second>>16)==GetSystemMetrics(1) && GetThreadDpiAwarenessContext()==(handle)0x22);
        ++notifications;
    }
    return DefWindowProcW(h,id,first,second);
}

static void windows(void) {
    cls.instance=GetModuleHandleW(0);
    cls.class_name=W("TransmuteDisplay");
    cls.proc=proc;
    CHECK(RegisterClassW(&cls) && SetThreadDpiAwarenessContext((handle)-4)==(handle)0x80006011);
    frame=CreateWindowExW(0,cls.class_name,0,0x90000000,100,150,90,60,0,0,cls.instance,0);
    child=CreateWindowExW(0,W("Static"),0,0x50000000,7,8,50,24,frame,(handle)42,cls.instance,0);
    CHECK(frame && child && SetThreadDpiAwarenessContext((handle)-2)==(handle)0x22);
    CHECK(GetWindowDpiAwarenessContext(frame)==(handle)0x22 && !GetWindowDpiAwarenessContext((handle)22));
    point p={3,4};
    CHECK(MapWindowPoints(child,desktop,&p,1)==(158<<16|107) && at(p,110,162));
    CHECK(MapWindowPoints(desktop,child,&p,1) && at(p,3,4));
    message m;
    CHECK(SetCursorPos(108,159) && SetCursorPos(110,162));
    CHECK(PeekMessageW(&m,0,0x200,0x200,1) && m.window==child && m.l==(4<<16|3) &&
          at(m.pos,110,162) && GetMessagePos()==(162<<16|110));
    CHECK(!PeekMessageW(&m,0,0x200,0x200,1) && !SetCapture(child));
    CHECK(SetCursorPos(105,157) && PeekMessageW(&m,0,0x200,0x200,1) &&
          m.window==child && (u32)m.l==0xfffffffe && ReleaseCapture());
}

static void changes(void) {
    rect r;
    point p;
    message m;
    // Only the specified fields matter. Preserve invalid, unselected values
    // in the caller's record and make CDS_TEST side-effect free.
    w.fields=WIDTH|HEIGHT;
    w.width=1280;
    w.height=720;
    w.depth=3;
    w.frequency=999;
    CHECK(!ChangeDisplaySettingsExW(W("\\\\.\\display1"),&w,0,UPDATE|TEST,0));
    CHECK(w.depth==3 && w.frequency==999 && !notifications);
    snapshot(1920,1080,1920,1080);
    CHECK(SaveDC(dc)==1 && IntersectClipRect(dc,4,5,1700,800)==2);
    CHECK(SetCursorPos(1900,1079));
    CHECK(!ChangeDisplaySettingsExA(ADAPTER,0,0,TEST,0) && !notifications);
    a.fields=WIDTH|HEIGHT;
    a.width=1280;
    a.height=720;
    CHECK(!ChangeDisplaySettingsExA(ADAPTER,&a,0,FULLSCREEN,0) && notifications==1);
    CHECK(GetThreadDpiAwarenessContext()==(handle)0x6011 && GetCursorPos(&p) && at(p,1279,719));
    CHECK(GetClipBox(dc,&r)==2 && box(r,4,5,1280,720) && RestoreDC(dc,-1));
    CHECK(PeekMessageW(&m,child,0x7e,0x7e,1) && m.w==32 && m.l==(720<<16|1280));
    snapshot(1280,720,1920,1080);
    a.width=800;
    a.height=600;
    CHECK(!ChangeDisplaySettingsA(&a,UPDATE|NORESET) && notifications==1);
    snapshot(1280,720,800,600);
    CHECK(!ChangeDisplaySettingsExW(0,0,0,0,0) && notifications==2);
    snapshot(800,600,800,600);
    CHECK(!ChangeDisplaySettingsW(&w,0) && notifications==2);
    CHECK(!ChangeDisplaySettingsW(&w,RESET) && notifications==3);
    w.width=1024;
    w.height=768;
    CHECK(!ChangeDisplaySettingsExW(W("\\\\.\\DISPLAY1"),&w,0,UPDATE|GLOBAL,0) && notifications==4);
    snapshot(1024,768,1024,768);
    CHECK(EnumDisplaySettingsA(0,0,&a) && !ChangeDisplaySettingsA(&a,0) && notifications==5);
    snapshot(1920,1080,1024,768);
    CHECK(!ChangeDisplaySettingsA(0,TEST) && notifications==5);
    CHECK(DestroyWindow(frame) && !IsWindow(child) && UnregisterClassW(cls.class_name,cls.instance));
}

int entry(u64 tag,u64 phase) {
    CHECK(tag==0x4453504c && phase<=3);
    handle user=GetModuleHandleW(W("user32.dll")), gdi=GetModuleHandleW(W("gdi32.dll"));
    CHECK(user && gdi && GetProcAddress(user,"EnumDisplayDevicesW") && !GetProcAddress(gdi,"EnumDisplayDevicesW"));
    CHECK(GetProcAddress(user,"SetCursorPos") && !GetProcAddress(gdi,"ChangeDisplaySettingsExA"));
    identify();
    dpi();
    open_desktop();
    if (phase==0) {
        devices();
        modes();
        failures();
        cursor();
        windows();
        changes();
    } else if (phase==1 || phase==2) {
        int width=phase==1 ? 1024 : 1920, height=phase==1 ? 768 : 1080;
        snapshot(width,height,width,height);
        cursor_state(0,0,0,0);
        CHECK(EnumDisplaySettingsW(0,7,&w) && !ChangeDisplaySettingsW(&w,FULLSCREEN));
        snapshot(640,480,width,height);
        CHECK(!ChangeDisplaySettingsA(0,0));
        snapshot(width,height,width,height);
    } else {
        // The driver must not trust a malformed prefix record or apply a
        // requested change when that setting cannot be committed.
        w.size=sizeof(w);
        CHECK(EnumDisplaySettingsW(0,7,&w) && !ChangeDisplaySettingsW(&w,TEST));
        CHECK(ChangeDisplaySettingsW(&w,UPDATE)==NOTUPDATED);
        CHECK(GetSystemMetrics(0)==1920 && GetSystemMetrics(1)==1080);
        a.size=sizeof(a);
        CHECK(!EnumDisplaySettingsA(0,(u32)-2,&a) && GetLastError()==1009);
        CHECK(EnumDisplaySettingsW(0,(u32)-1,&w) && w.width==1920 && w.height==1080);
        EMIT(w);
    }
    CHECK(ReleaseDC(desktop,dc) && !ReleaseDC(desktop,dc));
    return 0;
}
