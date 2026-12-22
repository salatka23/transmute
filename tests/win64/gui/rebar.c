#include "api.h"

typedef u64 (*wndproc)(handle,u32,u64,u64);
typedef struct {
    u32 style;
    wndproc proc;
    int class_extra, window_extra;
    handle instance, icon, cursor, background;
    const u16 *menu_name, *class_name;
} window_class;
typedef struct { int left,top,right,bottom; } rect;
typedef struct { int image,command; u8 state,style,reserved[6]; u64 data,text; } button;
typedef struct { handle from; u64 id; int code; } notification;
typedef struct {
    u32 bytes,mask,style,fore,back;
    u16* text;
    u32 capacity;
    int image;
    handle child;
    u32 min_width,min_height,width;
    handle bitmap;
    u32 id,height,max_height,step,ideal;
    u64 data;
    u32 header;
    rect chevron;
    u32 chevron_state;
} band;
typedef struct { int x,y; u32 flags; int index; } hit;
_Static_assert(sizeof(button)==32 && sizeof(band)==128 && __builtin_offsetof(band,data)==96 &&
               __builtin_offsetof(band,child)==40,"Win64 band and button layout");

IMPORT u16 RegisterClassW(const window_class*);
IMPORT int UnregisterClassW(const u16*,handle);
IMPORT handle CreateWindowExW(u32,const u16*,const u16*,u32,int,int,int,int,handle,handle,handle,handle);
IMPORT int DestroyWindow(handle);
IMPORT int IsWindow(handle);
IMPORT int IsWindowVisible(handle);
IMPORT int GetClientRect(handle,rect*);
IMPORT int GetDlgCtrlID(handle);
IMPORT handle GetParent(handle);
IMPORT handle SetParent(handle,handle);
IMPORT u64 DefWindowProcW(handle,u32,u64,u64);
IMPORT int InitCommonControlsEx(const u32*);
IMPORT u64 SendMessageW(handle,u32,u64,u64);
IMPORT handle CreateBitmap(int,int,u32,u32,const void*);
IMPORT int DeleteObject(handle);
IMPORT handle CreateToolbarEx(handle,u32,u32,int,handle,u64,const button*,int,int,int,int,int,u32);
IMPORT int ImageList_GetImageCount(handle);
IMPORT int ImageList_GetIconSize(handle,int*,int*);
IMPORT handle CreateStatusWindowW(u32,const u16*,handle,u32);
IMPORT handle CreateStatusWindowA(u32,const char*,handle,u32);
IMPORT int UpdateWindow(handle);
IMPORT int InvalidateRect(handle,const rect*,int);
IMPORT handle GetDC(handle);
IMPORT int ReleaseDC(handle,handle);
IMPORT u32 GetPixel(handle,int,int);

#define RB(n,w,l) SendMessageW(bar,0x400+(n),(u64)(w),(u64)(l))
#define TB(n,w,l) SendMessageW(tools,0x400+(n),(u64)(w),(u64)(l))
static const u32 classes[]={8,0x404};
static window_class cls;
static const button buttons[]={{0,101,4,0,{0},0x100000002ull,0},{1,102,4,0,{0},0,0}};
static const u32 pixels[]={0xff0000,0xff0000,0xff0000,0xff0000};
static u16 label[]={'T',0x3a9,0};
static u16 out[8];
static char ansi[16];
static handle bar,tools;
static band first,second,readback;
static int height_events,forwarded,failure,resize_events;
typedef struct { notification hdr; u32 index,id; rect content,area; } child_size;

static u64 proc(handle h,u32 msg,u64 w,u64 l) {
    if (msg==0x4e && l) {
        const notification* hdr=(notification*)l;
        if (bar && hdr->from==bar && hdr->code==-839) {
            child_size* info=(child_size*)l;
            if (info->id==1002 && info->content.right-info->content.left>42) {
                --info->content.right;
                ++resize_events;
            }
        }
        if (bar && hdr->from==bar && hdr->code==-831) { // RBN_HEIGHTCHANGE
            ++height_events;
            if (w!=17 || hdr->id!=17 || (int)RB(27,0,0)<0) failure=1;
        }
    }
    if (msg==0x111 && w==101 && (handle)l==tools) ++forwarded;
    return DefWindowProcW(h,msg,w,l);
}

int entry(void) {
    handle self=GetModuleHandleW(0);
    cls.proc=proc; cls.instance=self; cls.class_name=W("BandParent");
    if (!RegisterClassW(&cls) || !InitCommonControlsEx(classes)) return 1;
    handle parent=CreateWindowExW(0,cls.class_name,0,0x90000000,0,0,340,160,0,0,self,0);
    if (!parent) return 2;
    bar=CreateWindowExW(0,W("ReBarWindow32"),0,0x56000240,0,0,320,80,parent,(handle)17,self,0);
    if (!bar || RB(12,0,0) || RB(2,0,0)) return 3;
    // A button is 7 x 6 pixels larger than its picture. A button size in the
    // call stands for the size of the pictures.
    tools=CreateToolbarEx(parent,0,18,2,self,5,buttons,2,26,24,2,2,sizeof(button));
    if (!tools || TB(58,0,0)!=(30u<<16|33u) || !DestroyWindow(tools)) return 28;
    tools=CreateToolbarEx(bar,0x10000000,19,2,self,5,buttons,2,0,0,2,2,sizeof(button));
    if (!tools || GetParent(tools)!=bar || GetDlgCtrlID(tools)!=19 || TB(24,0,0)!=2) return 4;
    handle images=(handle)TB(49,0,0);
    button b;
    if (!images || ImageList_GetImageCount(images)!=2 || !TB(23,0,&b) || b.data!=buttons[0].data ||
        b.command!=101 || TB(25,102,0)!=1 || TB(58,0,0)!=(8u<<16|9u)) return 5;
    handle child=CreateWindowExW(0,W("Static"),W("Child"),0x50000000,0,0,8,8,bar,(handle)20,self,0);
    if (!child) return 6;
    first.bytes=sizeof(band); first.mask=1|4|16|32|64|256|1024;
    first.text=label; first.child=tools; first.min_width=60; first.min_height=24;
    first.width=150; first.id=1001; first.data=0x10000abcdeull;
    if (!RB(10,-1,&first) || RB(12,0,0)!=1) return 7;
    label[0]='?';
    second.bytes=sizeof(band); second.mask=1|16|32|64|256;
    second.style=1; second.child=child; second.min_width=40; second.min_height=30;
    second.width=90; second.id=1002;
    if (!RB(10,-1,&second) || RB(12,0,0)!=2 || RB(13,0,0)!=2 ||
        RB(16,1002,0)!=1 || (int)RB(16,9999,0)!=-1 || !height_events || failure) return 8;
    readback.bytes=sizeof(band); readback.mask=first.mask; readback.text=out; readback.capacity=8;
    if (!RB(28,0,&readback) || out[0]!='T' || out[1]!=0x3a9 || out[2] ||
        readback.child!=tools || readback.min_width!=60 || readback.id!=1001 ||
        readback.data!=first.data) return 9;
    rect a,d,r;
    if (!RB(9,0,&a) || !RB(9,1,&d) || a.bottom>d.top || d.bottom-d.top<30 ||
        RB(27,0,0)<54 || RB(14,1,0)<30 || !GetClientRect(child,&r) || r.right<40 || r.bottom<30 || !resize_events)
        return 10;
    hit point={a.left+1,a.top+1,0,-1};
    if (RB(8,0,&point) || point.index || !point.flags) return 11;
    if (!InvalidateRect(tools,0,1) || !UpdateWindow(tools) || !TB(29,0,&r)) return 12;
    handle dc=GetDC(tools);
    // Owned RT_BITMAP 5 has red at the upper-right pixel of its first glyph.
    if (!dc || GetPixel(dc,(r.left+r.right)/2,(r.top+r.bottom)/2-1)!=255 ||
        !ReleaseDC(tools,dc)) return 13;
    SendMessageW(bar,0x111,101,(u64)tools);
    if (forwarded!=1 || !RB(35,1,0) || IsWindowVisible(child) || RB(13,0,0)!=1 ||
        !RB(35,1,1) || !IsWindowVisible(child)) return 14;
    second.mask=1; second.style=0;
    if (!RB(11,1,&second) || RB(13,0,0)!=1 || !RB(14,0,0) || RB(14,0,0)!=RB(14,1,0) || !RB(39,1,0) ||
        RB(16,1001,0)!=1 || RB(16,1002,0)!=0 || RB(39,0,9)) return 15;
    readback.bytes=8;
    if (RB(28,0,&readback) || RB(10,-1,&readback) || RB(12,0,0)!=2) return 16;
    if (!RB(2,0,0) || !IsWindow(child) || SetParent(child,parent)!=bar ||
        !DestroyWindow(bar) || IsWindow(tools) || !IsWindow(child)) return 17;

    handle image=CreateBitmap(2,2,1,32,pixels);
    if (!image) return 18;
    tools=CreateToolbarEx(parent,0,31,1,0,(u64)image,buttons,1,0,0,2,2,sizeof(button));
    if (!tools || !DeleteObject(image) || ImageList_GetImageCount((handle)TB(49,0,0))!=1) return 19;
    if (CreateToolbarEx(parent,0,32,1,self,6,buttons,1,24,22,2,2,sizeof(button)) ||
        CreateToolbarEx(parent,0,32,1,self,5,buttons,1,24,22,2,2,4)) return 20;
    tools=CreateToolbarEx(parent,0,33,11,(handle)-1,4,buttons,2,0,0,0,0,sizeof(button));
    if (!tools || TB(24,0,0)!=2) return 23;
    images=(handle)TB(49,0,0);
    int dx,dy;
    if (!images || ImageList_GetImageCount(images)<11 || !ImageList_GetIconSize(images,&dx,&dy) ||
        dx!=16 || dy!=16 || !DestroyWindow(tools) || ImageList_GetImageCount(images)>0) return 24;
    label[0]='S';
    handle status=CreateStatusWindowW(0x50000000,label,parent,34);
    label[0]='?';
    if (!status || GetParent(status)!=parent || GetDlgCtrlID(status)!=34 ||
        SendMessageW(status,0x40c,0,0)!=2 || SendMessageW(status,0x40d,0,(u64)out)!=2 ||
        out[0]!='S' || out[1]!=0x3a9 || out[2]) return 25;
    if (!SendMessageW(status,0x404,2,(u64)(int[]){120,-1}) ||
        !SendMessageW(status,0x401,1,(u64)"OK") ||
        SendMessageW(status,0x402,1,(u64)ansi)!=2 || ansi[0]!='O' || ansi[1]!='K' || ansi[2] ||
        !GetClientRect(status,&r) || r.right!=340 || r.bottom<=0 || !DestroyWindow(status)) return 26;
    status=CreateStatusWindowA(0x50000000,"Ready",parent,35);
    if (!status || SendMessageW(status,0x403,0,0)!=5 ||
        SendMessageW(status,0x40d,0,(u64)out)!=5 || out[0]!='R' || out[4]!='y' || out[5]) return 27;
    if (!DestroyWindow(parent) || IsWindow(child) || IsWindow(tools) || failure ||
        !UnregisterClassW(cls.class_name,self)) return 21;
    return PRINT("GUI rebars and toolbars OK\n") ? 0 : 22;
}
