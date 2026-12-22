#include "api.h"

typedef u64 (*wndproc)(handle,u32,u64,u64);
typedef struct {
    u32 style;
    wndproc proc;
    int class_extra, window_extra;
    handle instance, icon, cursor, background;
    const u16 *menu_name, *class_name;
} window_class;
typedef struct { int x,y; } point;
typedef struct { int left,top,right,bottom; } rect;
typedef struct { u32 length,flags,show; point min,max; rect normal; } placement;
_Static_assert(sizeof(placement) == 44, "Win64 WINDOWPLACEMENT");

IMPORT u16 RegisterClassW(const window_class*);
IMPORT int UnregisterClassW(const u16*,handle);
IMPORT handle CreateWindowExW(u32,const u16*,const u16*,u32,int,int,int,int,handle,handle,handle,handle);
IMPORT int DestroyWindow(handle);
IMPORT u64 DefWindowProcW(handle,u32,u64,u64);
IMPORT handle GetWindow(handle,u32);
IMPORT handle GetAncestor(handle,u32);
IMPORT handle GetActiveWindow(void);
IMPORT handle GetLastActivePopup(handle);
IMPORT int SetForegroundWindow(handle);
IMPORT int BringWindowToTop(handle);
IMPORT int EnableWindow(handle,int);
IMPORT int IsWindowEnabled(handle);
IMPORT handle SetParent(handle,handle);
IMPORT handle GetParent(handle);
IMPORT int EnumChildWindows(handle,int (*)(handle,u64),u64);
IMPORT int EnumThreadWindows(u32,int (*)(handle,u64),u64);
IMPORT handle WindowFromPoint(point);
IMPORT handle ChildWindowFromPointEx(handle,point,u32);
IMPORT int IsIconic(handle);
IMPORT int IsZoomed(handle);
IMPORT int GetWindowPlacement(handle,placement*);
IMPORT int SetWindowPlacement(handle,const placement*);
IMPORT int GetWindowRect(handle,rect*);
IMPORT int MoveWindow(handle,int,int,int,int,int);
IMPORT int GetClassNameA(handle,char*,int);
IMPORT int GetWindowTextA(handle,char*,int);
IMPORT handle BeginDeferWindowPos(int);
IMPORT handle DeferWindowPos(handle,handle,handle,int,int,int,int,u32);
IMPORT int EndDeferWindowPos(handle);
IMPORT handle GetWindowDC(handle);
IMPORT int ReleaseDC(handle,handle);
IMPORT int IsThemeActive(void);
IMPORT int IsAppThemed(void);
IMPORT u32 SetWindowTheme(handle,const u16*,const u16*);
IMPORT handle OpenThemeData(handle,const u16*);
IMPORT u32 EnableThemeDialogTexture(handle,u32);
IMPORT u32 DrawThemeParentBackground(handle,handle,const rect*);
IMPORT int BufferedPaintRenderAnimation(handle,handle);
IMPORT u32 BufferedPaintStopAllAnimations(handle);
IMPORT u32 DwmSetWindowAttribute(handle,u32,const void*,u32);
IMPORT int SystemParametersInfoW(u32,u32,void*,u32);

static window_class cls;
static handle root,other,pane,child;
static int child_mask,thread_mask,enable_order,themes;
static char text[64];

static u64 proc(handle h,u32 id,u64 w,u64 l) {
    if (h == pane && id == 0x1f) enable_order = 10*enable_order + 1;
    if (h == pane && id == 0x0a) enable_order = 10*enable_order + (w ? 3 : 2);
    if (h == pane && id == 0x31a) ++themes;
    return DefWindowProcW(h,id,w,l);
}

static int visit(handle h,u64 context) {
    if (context == 0x1234567887654321ull) child_mask |= h == pane ? 1 : h == child ? 2 : 4;
    else thread_mask |= h == root ? 1 : h == other ? 2 : 4;
    return 1;
}

int entry(void) {
    handle self = GetModuleHandleW(0);
    cls.proc = proc;
    cls.instance = self;
    cls.class_name = W("Related");
    if (!RegisterClassW(&cls)) return 1;
    root = CreateWindowExW(0,cls.class_name,W("Editor"),0x90000000,10,20,260,150,0,0,self,0);
    other = CreateWindowExW(0,cls.class_name,W("Other"),0x90000000,400,40,170,130,0,0,self,0);
    pane = CreateWindowExW(0,cls.class_name,W("Pane"),0x50000000,4,7,130,80,root,(handle)7,self,0);
    child = CreateWindowExW(0,W("Edit"),W("Child"),0x50000000,5,6,40,20,pane,(handle)8,self,0);
    if (!root || !other || !pane || !child || GetWindow(root,5) != pane || GetWindow(pane,5) != child ||
        GetWindow(pane,4) || GetAncestor(child,1) != pane || GetAncestor(child,2) != root ||
        GetAncestor(child,3) != root) return 2;
    if (!SetForegroundWindow(root) || GetActiveWindow() != root || GetLastActivePopup(root) != root ||
        !BringWindowToTop(other) || GetWindow(root,3) != other || GetWindow(other,2) != root) return 3;
    if (!EnumChildWindows(root,visit,0x1234567887654321ull) || child_mask != 3 ||
        !EnumThreadWindows(GetCurrentThreadId(),visit,0) || thread_mask != 3) return 4;
    point client = {12,15}, screen = {22,35};
    if (ChildWindowFromPointEx(root,client,0) != pane || WindowFromPoint(screen) != child) return 5;
    /* IsWindowEnabled reports the window's own state, not that of its disabled parent. */
    if (EnableWindow(pane,0) || IsWindowEnabled(pane) || !IsWindowEnabled(child) ||
        ChildWindowFromPointEx(root,client,2) != root || !EnableWindow(pane,1) ||
        enable_order != 123 || !IsWindowEnabled(child)) return 6;
    if (SetParent(pane,child) || GetParent(pane) != root || SetParent(pane,other) != root ||
        GetParent(pane) != other || GetAncestor(child,2) != other || GetWindow(root,5)) return 7;
    rect r;
    if (!MoveWindow(pane,4,7,130,80,0) || !GetWindowRect(child,&r) || r.left != 409 || r.top != 53) return 8;
    handle batch = BeginDeferWindowPos(2);
    if (!batch || !(batch=DeferWindowPos(batch,root,0,11,21,0,0,0x15)) ||
        !(batch=DeferWindowPos(batch,other,0,300,30,0,0,0x15)) ||
        !GetWindowRect(other,&r) || r.left != 400 || !EndDeferWindowPos(batch) ||
        !GetWindowRect(child,&r) || r.left != 309 || r.top != 43) return 9;
    placement place;
    place.length = sizeof(place);
    if (!GetWindowPlacement(root,&place) || place.normal.left != 11 || IsIconic(root) || IsZoomed(root)) return 10;
    place.show = 2;
    if (!SetWindowPlacement(root,&place) || !IsIconic(root) || IsZoomed(root)) return 11;
    place.show = 1;
    if (!SetWindowPlacement(root,&place) || IsIconic(root) ||
        GetClassNameA(pane,text,64) != 7 || text[0] != 'R' || GetWindowTextA(child,text,64) != 5 ||
        text[0] != 'C' || text[5]) return 12;
    int value=1;
    if (IsThemeActive() || IsAppThemed() || SetWindowTheme(pane,W("Editor"),W("")) || themes != 1 ||
        OpenThemeData(pane,W("Button")) || EnableThemeDialogTexture(pane,2) ||
        DwmSetWindowAttribute(pane,20,&value,4) != 0x80263001u) return 13;
    if (!SystemParametersInfoW(0x103e,0,&value,0) || value ||
        !SystemParametersInfoW(0x1048,0,&value,0) || value) return 14;
    handle dc = GetWindowDC(pane);
    if (!dc || DrawThemeParentBackground(pane,dc,0) || BufferedPaintRenderAnimation(pane,dc) ||
        BufferedPaintStopAllAnimations(pane) || !ReleaseDC(pane,dc)) return 15;
    if (!DestroyWindow(root) || !DestroyWindow(other) || !UnregisterClassW(cls.class_name,self)) return 16;
    return PRINT("GUI related windows and theme state OK\n") ? 0 : 17;
}
