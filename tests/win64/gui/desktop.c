#include "api.h"

// This PE describes its own deterministic virtual monitor and never requests
// any desktop input. Its HWNDs are meaningful only inside the guest process.
typedef struct { int x,y; } point;
typedef struct { int left,top,right,bottom; } rect;
typedef struct { u32 size; rect monitor,work; u32 flags; u16 device[32]; } monitor_info;
typedef struct { u32 size,classes; } common;
typedef struct { handle window, after; int x,y,cx,cy; u32 flags; } position;
typedef u64 (*wndproc)(handle, u32, u64, u64);
typedef struct {
    u32 style;
    wndproc proc;
    int class_extra, window_extra;
    handle instance, icon, cursor, background;
    const u16 *menu_name, *class_name;
} window_class;
typedef struct { handle window; u32 id; u64 w,l; u32 time; point pos; u32 reserved; } message;
_Static_assert(sizeof(monitor_info) == 104 && sizeof(position) == 40 && sizeof(window_class) == 72,
               "Win64 desktop layouts");

IMPORT void InitCommonControls(void);
IMPORT int InitCommonControlsEx(const common*);
IMPORT int GetSystemMetrics(int);
IMPORT int SystemParametersInfoW(u32,u32,void*,u32);
IMPORT int SystemParametersInfoA(u32,u32,void*,u32);
IMPORT handle MonitorFromPoint(point,u32);
IMPORT handle MonitorFromRect(const rect*,u32);
IMPORT handle MonitorFromWindow(handle,u32);
IMPORT int GetMonitorInfoW(handle,monitor_info*);
IMPORT int EnumDisplayMonitors(handle,const rect*,int (*)(handle,handle,rect*,u64),u64);
IMPORT handle GetDC(handle);
IMPORT int ReleaseDC(handle,handle);
IMPORT int GetDeviceCaps(handle,int);
IMPORT handle CreatePen(int,int,u32);
IMPORT int GetObjectW(handle,int,void*);
IMPORT int DeleteObject(handle);
IMPORT u32 RegisterWindowMessageW(const u16*);
IMPORT u16 RegisterClassW(const window_class*);
IMPORT int UnregisterClassW(const u16*, handle);
IMPORT handle CreateWindowExW(u32,const u16*,const u16*,u32,int,int,int,int,handle,handle,handle,handle);
IMPORT int DestroyWindow(handle);
IMPORT int ShowWindow(handle,int);
IMPORT int IsWindowVisible(handle);
IMPORT int IsChild(handle,handle);
IMPORT handle FindWindowW(const u16*,const u16*);
IMPORT handle FindWindowExW(handle,handle,const u16*,const u16*);
IMPORT int SetWindowPos(handle,handle,int,int,int,int,u32);
IMPORT int GetWindowRect(handle,rect*);
IMPORT int GetClientRect(handle,rect*);
IMPORT int ClientToScreen(handle,point*);
IMPORT int ScreenToClient(handle,point*);
IMPORT int UpdateWindow(handle);
IMPORT u64 DefWindowProcW(handle,u32,u64,u64);
IMPORT u64 SetWindowLongPtrW(handle,int,u64);
IMPORT u64 CallWindowProcW(wndproc,handle,u32,u64,u64);
IMPORT u64 SendMessageW(handle,u32,u64,u64);
IMPORT int PostMessageW(handle,u32,u64,u64);
IMPORT int GetMessageW(message*,handle,u32,u32);
IMPORT int PeekMessageW(message*,handle,u32,u32,u32);
IMPORT int TranslateMessage(const message*);
IMPORT u64 DispatchMessageW(const message*);
IMPORT int GetWindowTextW(handle,u16*,int);

static window_class cls;
static handle monitor;
static wndproc previous;
static u32 visits, changing, changed, special, subclass, typed;
static u16 output[64];
static u32 metrics[126], ansi[86];

static int enumerated(handle h, handle dc, rect* area, u64 tag) {
    if (h != monitor || dc || tag != 0xabcdef012345ull || !area || area->left != 0 ||
        area->top != 0 || area->right != 1920 || area->bottom != 1080) return 0;
    ++visits;
    return 1;
}

static u64 proc(handle h, u32 id, u64 w, u64 l) {
    if (id == 0x46) { // WM_WINDOWPOSCHANGING
        position* p = (position*)l;
        if (p && p->window == h && p->x == 41 && p->y == 52 && p->cx == 155) {
            ++changing;
            p->cx = 160;
        }
    } else if (id == 0x47) { // WM_WINDOWPOSCHANGED
        const position* p = (const position*)l;
        if (p && p->window == h && p->x == 41 && p->y == 52 && p->cx == 160) ++changed;
    }
    return DefWindowProcW(h,id,w,l);
}

static u64 hooked(handle h, u32 id, u64 w, u64 l) {
    if (id == special) {
        ++subclass;
        return w ^ l;
    }
    if (id == 0x102 && w == 'x') ++typed;
    return CallWindowProcW(previous,h,id,w,l);
}

IMPORT u32 DwmGetColorizationColor(u32*,int*);
IMPORT u32 DwmIsCompositionEnabled(int*);
int entry(void) {
    u32 accent=0;
    int opaque=0, composition=1;
    if (DwmGetColorizationColor(&accent,&opaque) || accent!=0xff0078d7 || !opaque ||
        DwmIsCompositionEnabled(&composition) || composition ||
        DwmGetColorizationColor(0,&opaque)!=0x80070057u) return 50;
    handle pen = CreatePen(0,1,0xc0c0c0);
    u32 lp[4];
    if (!pen || GetObjectW(pen,sizeof(lp),lp) != sizeof(lp) || lp[0] || lp[1] != 1 || lp[2] ||
        lp[3] != 0xc0c0c0 || !DeleteObject(pen) || DeleteObject(pen)) return 32;
    common request = {4,4};
    if (InitCommonControlsEx(&request)) return 1;
    request.size = sizeof(request);
    if (!InitCommonControlsEx(&request)) return 2;
    InitCommonControls();
    if (GetSystemMetrics(0) != 1920 || GetSystemMetrics(1) != 1080 || GetSystemMetrics(80) != 1)
        return 3;
    handle screen = GetDC(0);
    if (!screen || GetDeviceCaps(screen,8) != GetSystemMetrics(0) ||
        GetDeviceCaps(screen,10) != GetSystemMetrics(1) || GetDeviceCaps(screen,88) != 96 ||
        GetDeviceCaps(screen,90) != 96 || !ReleaseDC(0,screen)) return 4;
    point p = {-1,-1};
    if (MonitorFromPoint(p,0)) return 5;
    monitor = MonitorFromPoint(p,2);
    monitor_info info;
    info.size = 9;
    if (!monitor || GetMonitorInfoW(monitor,&info)) return 6;
    info.size = sizeof(info);
    if (!GetMonitorInfoW(monitor,&info) || info.monitor.right != 1920 || info.monitor.bottom != 1080 ||
        info.work.bottom != 1040 || info.flags != 1 || info.device[0] != '\\') return 7;
    rect r;
    if (!SystemParametersInfoW(0x30,0,&r,0) || r.right != 1920 || r.bottom != 1040 ||
        MonitorFromRect(&r,0) != monitor) return 8;
    metrics[0] = sizeof(metrics);
    ansi[0] = sizeof(ansi);
    if (!SystemParametersInfoW(0x29,sizeof(metrics),metrics,0) ||
        !SystemParametersInfoA(0x29,sizeof(ansi),ansi,0) || !metrics[2] ||
        metrics[2] != ansi[2] || (int)metrics[6] >= 0 || !metrics[125]) return 9;
    if (!EnumDisplayMonitors(0,0,enumerated,0xabcdef012345ull) || visits != 1) return 10;
    special = RegisterWindowMessageW(W("Transmute.owned"));
    if (special < 0xc000 || special > 0xffff || RegisterWindowMessageW(W("Transmute.owned")) != special ||
        RegisterWindowMessageW(W("Transmute.other")) == special) return 11;
    cls.proc = proc;
    cls.instance = GetModuleHandleW(0);
    cls.class_name = W("TransmuteDesktop");
    u16 atom = RegisterClassW(&cls);
    if (!atom) return 12;
    handle frame = CreateWindowExW(0,cls.class_name,W("Editor"),0x80000000,8,7,130,80,0,0,cls.instance,0);
    handle edit = CreateWindowExW(0,W("Edit"),W(""),0x50000000,5,6,100,24,frame,(handle)7,cls.instance,0);
    handle status = CreateWindowExW(0,W("msctls_statusbar32"),W(""),0x50000000,0,55,120,25,
                                    frame,(handle)8,cls.instance,0);
    if (!frame || !edit || !status || IsWindowVisible(edit) || !IsChild(frame,edit) || IsChild(edit,frame))
        return 13;
    if (FindWindowW(W("TRANSMUTEDESKTOP"),W("editor")) != frame ||
        FindWindowW((const u16*)(u64)atom,0) != frame || FindWindowW(W("Edit"),0) ||
        FindWindowExW(frame,0,W("EDIT"),0) != edit || FindWindowExW(frame,edit,W("Edit"),0)) return 14;
    ShowWindow(frame,5);
    if (!IsWindowVisible(edit) || MonitorFromWindow(frame,0) != monitor) return 15;
    if (!SetWindowPos(frame,0,41,52,155,90,0x14) || changing != 1 || changed != 1) return 16;
    if (!GetWindowRect(frame,&r) || r.left != 41 || r.top != 52 || r.right != 201 || r.bottom != 142 ||
        !GetClientRect(frame,&r) || r.left || r.top || r.right != 160 || r.bottom != 90) return 17;
    if (!GetWindowRect(edit,&r) || r.left != 46 || r.top != 58 || r.right != 146 || r.bottom != 82)
        return 18;
    p.x = 2; p.y = 3;
    if (!ClientToScreen(edit,&p) || p.x != 48 || p.y != 61 ||
        !ScreenToClient(edit,&p) || p.x != 2 || p.y != 3) return 19;
    if (!SetWindowPos(frame,0,99,99,0,0,0x17) || !GetWindowRect(frame,&r) || r.left != 41 ||
        r.top != 52 || r.right != 201 || r.bottom != 142) return 20;
    previous = (wndproc)SetWindowLongPtrW(edit,-4,(u64)hooked);
    if (!previous || SendMessageW(edit,special,0xabcdef0011ull,0x91) != 0xabcdef0080ull || subclass != 1)
        return 21;
    int edges[2] = {50,-1}, copied[2];
    if (!SendMessageW(status,0x404,2,(u64)edges) || SendMessageW(status,0x406,2,(u64)copied) != 2 ||
        copied[0] != 50 || copied[1] != -1) return 22;
    if (!SendMessageW(status,0x40b,1,(u64)W("Ready Ω")) || SendMessageW(status,0x40c,1,0) != 7 ||
        SendMessageW(status,0x40d,1,(u64)output) != 7 || output[0] != 'R' || output[6] != 0x3a9)
        return 23;
    if (!UpdateWindow(status) || !UpdateWindow(edit)) return 24;
    if (!PostMessageW(edit,0x100,'X',1) || !PostMessageW(edit,0x101,'X',1)) return 25;
    message m;
    for (u32 i = 0; i < 2; ++i) {
        if (GetMessageW(&m,frame,0x100,0x101) != 1 || m.id != i+0x100 || !TranslateMessage(&m)) return 26;
        DispatchMessageW(&m);
    }
    if (!PeekMessageW(&m,frame,0x102,0x102,1) || m.id != 0x102 || m.w != 'x') return 27;
    DispatchMessageW(&m);
    if (typed != 1 || GetWindowTextW(edit,output,64) != 1 || output[0] != 'x' || output[1] != 0) return 28;
    if (SetWindowLongPtrW(edit,-4,(u64)previous) != (u64)hooked) return 29;
    if (!DestroyWindow(frame) || FindWindowW(cls.class_name,0) || !UnregisterClassW(cls.class_name,cls.instance))
        return 30;
    return PRINT("GUI virtual desktop, position and controls OK\n") ? 0 : 31;
}
