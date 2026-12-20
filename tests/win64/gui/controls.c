#include "api.h"

typedef u64 (*wndproc)(handle,u32,u64,u64);
typedef struct {
    u32 style;
    wndproc proc;
    int class_extra, window_extra;
    handle instance, icon, cursor, background;
    const u16 *menu_name, *class_name;
} window_class;

IMPORT u16 RegisterClassW(const window_class*);
IMPORT int UnregisterClassW(const u16*,handle);
IMPORT handle CreateWindowExW(u32,const u16*,const u16*,u32,int,int,int,int,handle,handle,handle,handle);
IMPORT int DestroyWindow(handle);
IMPORT u64 DefWindowProcW(handle,u32,u64,u64);
IMPORT int SetPropW(handle,const u16*,handle);
IMPORT handle GetPropW(handle,const u16*);
IMPORT handle RemovePropW(handle,const u16*);
#define ID(n) ((const u16*)(u64)(n))

typedef struct {
    u32 mask, state, state_mask;
    u16* text;
    int capacity,image;
    u64 data;
} tab;
typedef struct { int bitmap,command; u8 state,style,reserved[6]; u64 data,text; } button;
typedef struct { int left,top,right,bottom; } rect;
typedef struct { handle color,mask; int unused[2]; rect area; } image_info;
_Static_assert(sizeof(tab) == 40 && sizeof(button) == 32 && sizeof(image_info) == 40,"Win64 controls");

IMPORT int InitCommonControlsEx(const u32*);
IMPORT u64 SendMessageW(handle,u32,u64,u64);
IMPORT handle SetCapture(handle);
IMPORT handle GetCapture(void);
IMPORT int ReleaseCapture(void);
IMPORT handle CreateBitmap(int,int,u32,u32,const void*);
IMPORT int DeleteObject(handle);
IMPORT handle ImageList_Create(int,int,u32,int,int);
IMPORT int ImageList_Add(handle,handle,handle);
IMPORT int ImageList_GetImageInfo(handle,int,image_info*);
IMPORT int ImageList_Destroy(handle);
IMPORT int UpdateWindow(handle);
IMPORT int InvalidateRect(handle,const rect*,int);
IMPORT handle GetDC(handle);
IMPORT int ReleaseDC(handle,handle);
IMPORT u32 GetPixel(handle,int,int);

static const u32 classes[] = {8,12};
static u16 label[] = {'A',0x03a9,0};
static u16 returned[16];
static tab item = {11,0,0,label,0,0,0x76543210abcdef12ull};
static const u32 pixels[] = {0xff0000,0xff0000,0xff0000,0xff0000};
static const button buttons[] = {{0,41,4,0,{0},0x100000002ull,0},{-2,42,4,0,{0},0,0}};
static handle captured;

static window_class cls;
static int props;
static u64 proc(handle h,u32 id,u64 w,u64 l) {
    if (id == 0x215) captured = (handle)l;
    if (id == 1) props = SetPropW(h,W("Transmute.State"),0);
    if (id == 2 && RemovePropW(h,ID(0xc123)) == h) ++props;
    return DefWindowProcW(h,id,w,l);
}

int entry(void) {
    handle self = GetModuleHandleW(0);
    cls.proc = proc;
    cls.instance = self;
    cls.class_name = W("TransmuteControls");
    if (!RegisterClassW(&cls)) return 1;
    handle frame = CreateWindowExW(0,cls.class_name,W("Editor"),0x80000000,0,0,240,100,0,0,self,0);
    if (!frame || !props || GetPropW(frame,W("transmute.state")) ||
        !SetPropW(frame,W("Transmute.State"),self) || GetPropW(frame,W("TRANSMUTE.STATE")) != self ||
        !SetPropW(frame,ID(0xc123),frame) || RemovePropW(frame,W("Transmute.State")) != self ||
        GetPropW(frame,W("Transmute.State")) || GetPropW(frame,ID(0xc123)) != frame) return 2;
    if (!InitCommonControlsEx(classes)) return 3;
    handle tabs = CreateWindowExW(0,W("SysTabControl32"),0,0x50000400,0,0,240,26,frame,(handle)10,self,0);
    handle tools = CreateWindowExW(0,W("ToolbarWindow32"),0,0x50000000,0,28,240,26,frame,(handle)11,self,0);
    if (!tabs || !tools || GetPropW(tabs,ID(0xc123))) return 4;
    if (SetCapture(frame) || SetCapture(tools) != frame || GetCapture() != tools || captured != tools ||
        !ReleaseCapture() || GetCapture()) return 5;
    handle list = ImageList_Create(2,2,32,1,1);
    handle image = CreateBitmap(2,2,1,32,pixels);
    if (!image || !list || ImageList_Add(list,image,0) != 0 || !DeleteObject(image)) return 6;
    image_info info;
    if (!ImageList_GetImageInfo(list,0,&info) || !info.color || info.mask ||
        info.area.right - info.area.left != 2 || info.area.bottom - info.area.top != 2) return 7;
    if (SendMessageW(tabs,0x1303,0,(u64)list) || SendMessageW(tabs,0x1302,0,0) != (u64)list ||
        SendMessageW(tabs,0x133e,0,(u64)&item) != 0 || SendMessageW(tabs,0x130b,0,0) != 0) return 8;
    label[0] = 'B';
    if (SendMessageW(tabs,0x133e,1,(u64)&item) != 1 || SendMessageW(tabs,0x1304,0,0) != 2 ||
        SendMessageW(tabs,0x130c,1,0) != 0 || SendMessageW(tabs,0x130b,0,0) != 1) return 9;
    item.text = returned; item.capacity = 16; item.image = -1; item.data = 0;
    if (!SendMessageW(tabs,0x133c,0,(u64)&item) || returned[0] != 'A' || returned[1] != 0x03a9 ||
        returned[2] || item.image != 0 || item.data != 0x76543210abcdef12ull ||
        SendMessageW(tabs,0x133c,2,(u64)&item)) return 10;
    rect r;
    if (!SendMessageW(tabs,0x130a,1,(u64)&r) || r.left < 1 || r.right <= r.left ||
        !SendMessageW(tabs,0x1308,0,0) || SendMessageW(tabs,0x1304,0,0) != 1 ||
        SendMessageW(tabs,0x130b,0,0)) return 11;
    SendMessageW(tools,0x41e,sizeof(button),0);
    if (SendMessageW(tools,0x430,0,(u64)list) || SendMessageW(tools,0x431,0,0) != (u64)list ||
        !SendMessageW(tools,0x444,2,(u64)buttons) || SendMessageW(tools,0x418,0,0) != 2 ||
        SendMessageW(tools,0x419,42,0) != 1) return 12;
    button b;
    if (!SendMessageW(tools,0x417,0,(u64)&b) || b.data != buttons[0].data || b.command != 41 ||
        !SendMessageW(tools,0x401,42,0) || SendMessageW(tools,0x409,42,0) ||
        !SendMessageW(tools,0x402,42,1) || !SendMessageW(tools,0x40a,42,0)) return 13;
    if (!SendMessageW(tools,0x41d,0,(u64)&r) || !InvalidateRect(tools,0,1) || !UpdateWindow(tools) ||
        !InvalidateRect(tabs,0,1) || !UpdateWindow(tabs)) return 14;
    handle dc = GetDC(tools);
    int red = 0;
    for (int y = r.top; y < r.bottom; ++y)
        for (int x = r.left; x < r.right; ++x) red += GetPixel(dc,x,y) == 255;
    if (!ReleaseDC(tools,dc) || red != 4) return 15;
    if (!SendMessageW(tools,0x416,1,0) || SendMessageW(tools,0x418,0,0) != 1 ||
        !SendMessageW(tabs,0x1309,0,0) || (int)SendMessageW(tabs,0x130b,0,0) != -1) return 16;
    if (SendMessageW(tabs,0x1303,0,0) != (u64)list || SendMessageW(tools,0x430,0,0) != (u64)list ||
        !ImageList_Destroy(list)) return 17;
    if (!DestroyWindow(frame) || props != 2 || GetPropW(frame,ID(0xc123)) ||
        !UnregisterClassW(cls.class_name,self)) return 18;
    return PRINT("GUI common controls OK\n") ? 0 : 19;
}
