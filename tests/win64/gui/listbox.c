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
typedef struct { u32 type,id,item,width,height; u64 data; } measure;
typedef struct { u32 type,id,item,action,state; handle window,dc; rect bounds; u64 data; } draw;
typedef struct { u32 type,id,item; handle window; u64 data; } deletion;
typedef struct { u32 type,id; handle window; u32 first; u64 x; u32 second; u64 y; u32 locale; } compare;
_Static_assert(sizeof(measure)==32 && sizeof(draw)==64 && sizeof(deletion)==32 &&
               sizeof(compare)==56,"Win64 owner-draw notifications");

IMPORT u16 RegisterClassW(const window_class*);
IMPORT int UnregisterClassW(const u16*,handle);
IMPORT handle CreateWindowExW(u32,const u16*,const u16*,u32,int,int,int,int,handle,handle,handle,handle);
IMPORT u64 DefWindowProcW(handle,u32,u64,u64);
IMPORT u64 SendMessageW(handle,u32,u64,u64);
IMPORT u64 SendMessageA(handle,u32,u64,u64);
IMPORT int DestroyWindow(handle);
IMPORT handle SetFocus(handle);
IMPORT handle GetFocus(void);
IMPORT handle GetDC(handle);
IMPORT int ReleaseDC(handle,handle);
IMPORT u32 SetPixel(handle,int,int,u32);
IMPORT u32 GetPixel(handle,int,int);

#define S(h,n,w,l) SendMessageW(h,n,(u64)(w),(u64)(l))
#define B(n,w,l) S(box,0x180+(n),w,l)
#define A(n,w,l) SendMessageA(box,0x180+(n),(u64)(w),(u64)(l))
#define TAG 0x1234567887654321ull
#define ERROR ((u64)-1)
static window_class cls;
static handle self,parent,box;
static int failed,selected,doubled,focused,blurred,delete_selected,removed,measured,drawn,compared;
static int keys,characters,delete_nested;
static handle saved_dc;
static u16 units[64];
static char bytes[64];

static int same_a(const char* x,const char* y) {
    while (*x && *x==*y) { ++x; ++y; }
    return *x==*y;
}
static int same_w(const u16* x,const u16* y) {
    while (*x && *x==*y) { ++x; ++y; }
    return *x==*y;
}

static u64 proc(handle h,u32 msg,u64 w,u64 l) {
    if (msg==0x111 && l && (handle)l==box) {
        if ((w&0xffff)!=11 && (w&0xffff)!=12) failed=1;
        switch ((u16)(w>>16)) {
        case 1: // LBN_SELCHANGE is synchronous, including nested deletion.
            ++selected;
            if (delete_selected) {
                delete_selected=0;
                if (B(8,0,0)!=1 || B(2,1,0)!=2) failed=2;
            }
            break;
        case 2: ++doubled; break;
        case 4: ++focused; break;
        case 5: ++blurred; break;
        }
        return 0;
    }
    if (msg==0x2e || msg==0x2f) { // WM_VKEYTOITEM and WM_CHARTOITEM
        if ((handle)l!=box || (w>>16)!=(keys ? 2 : 0)) failed=8;
        if (msg==0x2e) {
            ++keys;
            if ((u16)w==0x28) return 2;
            if ((u16)w==0x26) return (u64)-2;
            return (u64)-1;
        }
        ++characters;
        return (u16)w=='j' ? 1 : (u64)-1;
    }
    if (msg==0x2c) { // WM_MEASUREITEM
        measure *m=(measure*)l;
        if (m->type!=2 || m->id!=w || (w!=13 && w!=14 && w!=15)) failed=3;
        ++measured;
        m->height=w==15 ? 11+7*m->item : 19;
        if (w==15 && (m->item>2 || m->data!=TAG+m->item)) failed=9;
        return 1;
    }
    if (msg==0x39) { // WM_COMPAREITEM
        compare *m=(compare*)l;
        if (m->type!=2 || m->id!=13 || w!=13 || m->window!=box) failed=4;
        ++compared;
        return m->x==m->y ? 0 : m->x>m->y ? 1 : (u64)-1;
    }
    if (msg==0x2b) { // WM_DRAWITEM
        draw *m=(draw*)l;
        if (m->type!=2 || m->id!=w || w!=13 || !m->dc || m->window!=box ||
            m->item>=3 || m->data!=TAG+m->item || m->bounds.top!=19*(int)m->item ||
            m->bounds.bottom!=19*(int)(m->item+1) || !(m->action&1)) failed=5;
        if (SetPixel(m->dc,2,m->bounds.top+1,0x120030+m->item)!=0x120030+m->item) failed=6;
        saved_dc=m->dc;
        ++drawn;
        return 1;
    }
    if (msg==0x2d) {
        deletion *m=(deletion*)l;
        if (m->type!=2 || (m->id!=13 && m->id!=15) || m->window!=box ||
            m->data<TAG || m->data>TAG+2) failed=7;
        ++removed;
        if (delete_nested) {
            delete_nested=0;
            if (B(2,m->item,0)!=ERROR || B(2,0,0)!=2) failed=10;
        }
        return 1;
    }
    return DefWindowProcW(h,msg,w,l);
}

static handle create(unsigned id,unsigned style) {
    return CreateWindowExW(0,W("ListBox"),0,0x50000000|style,0,0,160,80,
                           parent,(handle)(u64)id,self,0);
}

int entry(void) {
    self=GetModuleHandleW(0);
    cls.proc=proc; cls.instance=self; cls.class_name=W("BoxParent");
    if (!RegisterClassW(&cls)) return 1;
    parent=CreateWindowExW(0,cls.class_name,0,0x90000000,0,0,200,180,0,0,self,0);
    if (!parent || !(box=create(11,3))) return 2; // LBS_SORT | LBS_NOTIFY
    if (B(11,0,0) || B(8,0,0)!=ERROR || B(9,0,units)!=ERROR || B(2,-1,0)!=ERROR)
        return 3;
    if (B(0,0,W("Zulu")) || A(0,0,"beta") || B(0,0,W("Alpha")) || B(11,0,0)!=3 ||
        B(9,1,units)!=4 || !same_w(units,W("beta"))) return 4;
    if (B(26,1,TAG) || B(25,1,0)!=TAG || B(6,1,0)!=1 || B(8,0,0)!=1 || selected) return 5;
    // Explicit insertion does not use LBS_SORT. ANSI lengths count bytes.
    if (A(1,1,"Ω雪")!=1 || B(25,2,0)!=TAG || B(8,0,0)!=2 || A(10,1,0)!=5 ||
        B(10,1,0)!=2 || A(9,1,bytes)!=5 || !same_a(bytes,"Ω雪") ||
        B(9,1,units)!=2 || !same_w(units,W("Ω雪"))) return 6;
    if (B(15,2,W("al"))!=0 || A(34,-1,"BETA")!=2 || B(34,-1,W("be"))!=ERROR ||
        A(12,-1,"zu")!=3 || B(8,0,0)!=3 || selected) return 7;
    if (B(2,1,0)!=3 || B(8,0,0)!=2 || B(25,1,0)!=TAG || B(6,-1,0)!=ERROR ||
        B(8,0,0)!=ERROR || B(16,0,0)!=ERROR || B(5,1,0)!=ERROR || B(39,8,0)!=ERROR) return 8;
    if (B(32,0,22) || B(33,0,0)!=22 || B(20,280,0) || B(19,0,0)!=280) return 9;
    rect r;
    if (B(24,1,&r)==ERROR || r.top!=22 || r.bottom!=44 || B(41,0,0x00180008)!=1 ||
        B(41,0,0xffff0008)!=0x10000) return 10;
    if (B(6,0,0) || selected) return 11;
    SetFocus(box);
    S(box,0x100,0x28,0);
    if (focused!=1 || selected!=1 || B(8,0,0)!=1) return 12;
    S(box,0x201,1,0x00040008);
    S(box,0x202,0,0x00040008);
    S(box,0x203,1,0x00040008);
    if (B(8,0,0) || selected!=2 || doubled!=1 || GetFocus()!=box || failed) return 13;
    delete_selected=1;
    S(box,0x100,0x28,0);
    SetFocus(parent);
    if (delete_selected || B(11,0,0)!=2 || failed || blurred!=1 || selected!=3 ||
        B(4,0,0) || B(11,0,0) || !DestroyWindow(box)) return 14;

    box=create(12,0x801); // LBS_EXTENDEDSEL | LBS_NOTIFY
    if (!box || B(40,8,128)==ERROR) return 15;
    for (unsigned i=0;i<8;i++) if (B(0,0,W("row"))!=i) return 16;
    int indexes[4]={-1,-1,-1,99};
    if (B(6,1,0)!=ERROR || B(3,1,5) || B(16,0,0)!=5 || B(3,4,3) ||
        B(16,0,0)!=3 || B(17,3,indexes)!=3 || indexes[0]!=1 || indexes[1]!=2 ||
        indexes[2]!=5 || indexes[3]!=99 || B(7,3,0) || !B(7,5,0)) return 17;
    if (B(5,0,-1) || B(16,0,0) || B(27,1,0x00060003) || B(16,0,0)!=4 ||
        B(28,3,0) || B(29,0,0)!=3 || B(30,6,0) || B(31,0,0)!=6 ||
        B(8,0,0)!=6 || selected!=3 || B(14,0,0)==0) return 18;
    if (B(23,0,0) || B(14,0,0) || !DestroyWindow(box)) return 19;

    box=create(13,0x12); // LBS_OWNERDRAWFIXED | LBS_SORT, no strings
    if (!box || measured!=1 || B(33,0,0)!=19) return 20;
    if (A(0,0,TAG+2) || B(0,0,TAG) || B(0,0,TAG+1)!=1 || !compared ||
        B(25,0,0)!=TAG || B(25,1,0)!=TAG+1 || B(25,2,0)!=TAG+2) return 21;
    S(box,15,0,0);
    handle dc=GetDC(box);
    if (!dc || drawn!=3 || failed || GetPixel(dc,2,1)!=0x120030 ||
        GetPixel(dc,2,39)!=0x120032 || !ReleaseDC(box,dc) || ReleaseDC(box,saved_dc)) return 22;
    if (B(2,1,0)!=2 || removed!=1 || B(4,0,0) || removed!=3 || !DestroyWindow(box)) return 23;

    box=create(14,0x2010); // LBS_NODATA | LBS_OWNERDRAWFIXED
    if (!box || measured!=2 || B(39,1000000,0) || B(11,0,0)!=1000000 ||
        S(box,0x20a,(u64)(u16)-120<<16,0) || B(14,0,0)!=3 || S(box,0x115,6,0) || B(14,0,0) ||
        B(6,999999,0)!=999999 || B(8,0,0)!=999999 || B(39,8,0) ||
        B(8,0,0)!=ERROR || B(11,0,0)!=8 || B(39,-1,0)!=ERROR || B(11,0,0)!=8) return 24;
    if (!DestroyWindow(box) || !(box=create(15,0x420))) return 25;
    for (unsigned i=0;i<3;i++) if (B(0,0,TAG+i)!=i) return 26;
    if (measured!=5 || B(33,0,0)!=11 || B(33,1,0)!=18 || B(33,2,0)!=25 ||
        B(32,1,256)!=ERROR || B(32,1,20) || B(24,2,&r)==ERROR || r.top!=31 || r.bottom!=56)
        return 27;
    if (B(6,0,0)) return 28;
    S(box,0x100,0x28,0);
    S(box,0x100,0x26,0);
    S(box,0x102,'j',0);
    if (keys!=2 || characters!=1 || B(8,0,0)!=1 || failed) return 29;
    delete_nested=1;
    if (B(2,2,0)!=1 || delete_nested || removed!=5 || B(25,0,0)!=TAG+1 ||
        !DestroyWindow(box) || removed!=6) return 30;
    if (failed || !DestroyWindow(parent) || !UnregisterClassW(cls.class_name,self))
        return 31+failed;
    return PRINT("GUI list boxes OK\n") ? 0 : 42;
}
