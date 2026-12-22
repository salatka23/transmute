#include "api.h"

// What Static and Button controls draw, and who gets the mouse over them.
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
typedef struct { u32 type,id,item,action,state,pad; handle hwnd,dc; rect area; u64 data; } draw_item;
_Static_assert(sizeof(draw_item) == 64, "Win64 DRAWITEMSTRUCT");

IMPORT u16 RegisterClassW(const window_class*);
IMPORT handle CreateWindowExW(u32,const u16*,const u16*,u32,int,int,int,int,handle,handle,handle,handle);
IMPORT int DestroyWindow(handle);
IMPORT u64 DefWindowProcW(handle,u32,u64,u64);
IMPORT u64 SendMessageW(handle,u32,u64,u64);
IMPORT handle WindowFromPoint(point);
IMPORT int GetWindowRect(handle,rect*);
IMPORT int UpdateWindow(handle);
IMPORT int InvalidateRect(handle,const rect*,int);
IMPORT int EnableWindow(handle,int);
IMPORT handle GetDC(handle);
IMPORT int ReleaseDC(handle,handle);
IMPORT int FillRect(handle,const rect*,handle);
IMPORT u32 GetPixel(handle,int,int);
IMPORT handle CreateSolidBrush(u32);
IMPORT handle CreateCompatibleDC(handle);
IMPORT handle CreateCompatibleBitmap(handle,int,int);
IMPORT handle SelectObject(handle,handle);
IMPORT int DeleteDC(handle);
IMPORT int DeleteObject(handle);

enum { RED=0x0000ff, GREEN=0x00ff00, BLUE=0xff0000, CHILD=0x50000000, NOTIFY=0x100 };
static handle red,blue,colored;
static u32 clicks,seen,state;

static u64 proc(handle h,u32 id,u64 w,u64 l) {
    if (id == 0x2b) { // WM_DRAWITEM
        const draw_item* item = (const draw_item*)l;
        if (item->id == w && item->action == 1) seen |= item->type == 5 ? 1 : item->type == 4 ? 2 : 4;
        state = item->state;
        FillRect(item->dc,&item->area,red);
        return 1;
    }
    if (id == 0x138 && (handle)l == colored) return (u64)blue; // WM_CTLCOLORSTATIC
    if (id == 0x111 && !(w>>16)) ++clicks;
    return DefWindowProcW(h,id,w,l);
}

static u32 pixel(handle h,int x,int y) {
    handle dc = GetDC(h);
    u32 color = GetPixel(dc,x,y);
    ReleaseDC(h,dc);
    return color;
}

static handle add(handle root,const u16* name,u32 style,int id,int y) {
    return CreateWindowExW(0,name,W(""),CHILD|style,10,y,60,20,root,(handle)(u64)id,GetModuleHandleW(0),0);
}

int entry(void) {
    window_class cls = {0};
    cls.proc = proc;
    cls.instance = GetModuleHandleW(0);
    cls.class_name = W("Faces");
    if (!RegisterClassW(&cls)) return 1;
    red = CreateSolidBrush(RED);
    blue = CreateSolidBrush(BLUE);
    handle root = CreateWindowExW(0,cls.class_name,W("Faces"),0x90000000,20,30,300,300,0,0,cls.instance,0);
    if (!root) return 2;

    // A static control lets the mouse through unless it has SS_NOTIFY.
    handle quiet = add(root,W("Static"),0,1,10), loud = add(root,W("Static"),NOTIFY,2,40);
    rect a,b;
    GetWindowRect(quiet,&a);
    GetWindowRect(loud,&b);
    point over_quiet = {a.left+5,a.top+5}, over_loud = {b.left+5,b.top+5};
    if (WindowFromPoint(over_quiet) != root || WindowFromPoint(over_loud) != loud) return 3;
    if (SendMessageW(quiet,0x84,0,0) != (u64)-1 || SendMessageW(loud,0x84,0,0) != 1) return 4;
    SendMessageW(quiet,0x201,1,0);
    if (clicks) return 5;
    SendMessageW(loud,0x201,1,0);
    if (clicks != 1) return 6;

    // The parent's brush is the background.
    colored = add(root,W("Static"),0,3,70);
    UpdateWindow(root);
    UpdateWindow(colored);
    if (pixel(colored,30,10) != BLUE) return 7;

    // Owner draw. A disabled control says so.
    handle custom = add(root,W("Static"),0xd,4,100), button = add(root,W("Button"),0xb,5,130);
    UpdateWindow(custom);
    UpdateWindow(button);
    if (seen != 3 || pixel(custom,1,1) != RED || pixel(button,59,19) != RED) return 8;
    EnableWindow(button,0);
    UpdateWindow(button);
    if (state != 4) return 9;

    // Pictures. The program keeps them; the static control takes their size.
    handle screen = GetDC(0), dc = CreateCompatibleDC(screen), bitmap = CreateCompatibleBitmap(screen,24,12);
    handle old = SelectObject(dc,bitmap), green = CreateSolidBrush(GREEN);
    rect all = {0,0,24,12};
    FillRect(dc,&all,green);
    SelectObject(dc,old);
    DeleteDC(dc);
    ReleaseDC(0,screen);
    handle shown = add(root,W("Static"),0xe,6,160), label = add(root,W("Static"),0,7,190);
    if (SendMessageW(shown,0x172,0,(u64)bitmap) || (handle)SendMessageW(shown,0x173,0,0) != bitmap ||
        !GetWindowRect(shown,&a) || a.right-a.left != 24 || a.bottom-a.top != 12) return 10;
    UpdateWindow(shown);
    if (pixel(shown,0,0) != GREEN || pixel(shown,23,11) != GREEN) return 11;
    if (SendMessageW(label,0x172,0,(u64)bitmap) || SendMessageW(label,0x173,0,0)) return 12; // not a picture control
    handle face = add(root,W("Button"),0x80,8,220); // BS_BITMAP
    if (SendMessageW(face,0xf7,0,(u64)bitmap) || (handle)SendMessageW(face,0xf6,0,0) != bitmap ||
        SendMessageW(face,0xf6,1,0)) return 13;
    UpdateWindow(face);
    if (pixel(face,30,10) != GREEN || pixel(face,5,10) == GREEN) return 14; // in the middle
    if ((handle)SendMessageW(face,0xf7,0,0) != bitmap || SendMessageW(face,0xf6,0,0)) return 15;
    UpdateWindow(face);
    if (pixel(face,30,10) == GREEN) return 16;

    if (!DestroyWindow(root) || !DeleteObject(bitmap) || !DeleteObject(green) ||
        !DeleteObject(red) || !DeleteObject(blue)) return 17;
    return PRINT("GUI faces OK\n") ? 0 : 18;
}
