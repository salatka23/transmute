// Freestanding interactive PE. Also driven headlessly by viewer.py.
#include "api.h"

typedef u64 (*wndproc)(handle,u32,u64,u64);
typedef struct {
    u32 size,style;
    wndproc proc;
    int class_extra,window_extra;
    handle instance,icon,cursor,background;
    const u16 *menu_name,*class_name;
    handle small_icon;
} window_class;
typedef struct { int left,top,right,bottom; } rect;
typedef struct { handle dc; int erase; rect dirty; int restore,update; u8 reserved[32]; } paint;
typedef struct { handle window; u32 id; u64 w,l; u32 time; int x,y; u32 reserved; } message;
IMPORT u16 RegisterClassExW(const window_class*);
IMPORT handle CreateWindowExW(u32,const u16*,const u16*,u32,int,int,int,int,handle,handle,handle,handle);
IMPORT handle SetFocus(handle);
IMPORT int GetWindowTextW(handle,u16*,int);
IMPORT int InvalidateRect(handle,const rect*,int);
IMPORT u64 DefWindowProcW(handle,u32,u64,u64);
IMPORT void PostQuitMessage(int);
IMPORT int GetMessageW(message*,handle,u32,u32);
IMPORT int TranslateMessage(const message*);
IMPORT u64 DispatchMessageW(const message*);
IMPORT handle BeginPaint(handle,paint*);
IMPORT int EndPaint(handle,const paint*);
IMPORT int FillRect(handle,const rect*,handle);
IMPORT handle CreateSolidBrush(u32);
IMPORT int DeleteObject(handle);
IMPORT u32 GetPixel(handle,int,int);
IMPORT u32 SetTextColor(handle,u32);
IMPORT int SetBkMode(handle,int);
IMPORT int TextOutW(handle,int,int,const u16*,int);

static window_class cls;
static handle editor;
static u32 changed,painted,failed,sample;
static u16 text[64];

static int draw(handle window) {
    paint ps;
    const rect background={0,0,500,186},accent={0,0,9,186},swatch={24,118,315,160};
    handle dc=BeginPaint(window,&ps);
    if (!dc) return 0;
    handle dark=CreateSolidBrush(0x302319),color=CreateSolidBrush(changed?0x54a8fa:0xb8ce40);
    if (!dark || !color || !FillRect(dc,&background,dark) || !FillRect(dc,&accent,color) ||
        !FillRect(dc,&swatch,color) || !SetBkMode(dc,1)) return 0;
    SetTextColor(dc,0xffffff);
    static const u16 label[]=u"Type below, then click Change color.";
    if (!TextOutW(dc,24,20,label,sizeof(label)/2-1)) return 0;
    sample=GetPixel(dc,30,125);
    ++painted;
    return DeleteObject(dark) && DeleteObject(color) && EndPaint(window,&ps);
}

static u64 procedure(handle window,u32 id,u64 w,u64 l) {
    if (id==1) {
        editor=CreateWindowExW(0,W("EDIT"),W(""),0x50000000,24,56,452,34,
                               window,(handle)100,cls.instance,0);
        handle action=CreateWindowExW(0,W("BUTTON"),W("Change color"),0x50000000,334,118,142,42,
                                     window,(handle)101,cls.instance,0);
        return editor && action ? 0 : (u64)-1;
    }
    if (id==15) {
        if (!draw(window)) { failed=1; PostQuitMessage(1); }
        return 0;
    }
    if (id==0x111 && w==101) {
        changed=!changed;
        InvalidateRect(window,0,0);
        SetFocus(editor);
        return 0;
    }
    if (id==16) GetWindowTextW(editor,text,64);
    if (id==2) PostQuitMessage(0);
    return DefWindowProcW(window,id,w,l);
}

int entry(u32 scripted) {
    cls.size=sizeof(cls);
    cls.proc=procedure;
    cls.instance=GetModuleHandleW(0);
    cls.class_name=W("TransmuteViewer");
    if (!RegisterClassExW(&cls)) return 1;
    handle root=CreateWindowExW(0,cls.class_name,W("Win64 viewer"),0x10cf0000,40,40,500,186,
                                0,0,cls.instance,0);
    if (!root) return 2;
    SetFocus(editor);
    message msg;
    for (;;) {
        int status=GetMessageW(&msg,0,0,0);
        if (status<0) return 3;
        if (!status) break;
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    if (failed || !painted) return 4;
    if (scripted && (painted<2 || !changed || sample!=0x54a8fa ||
        text[0]!='M' || text[1]!='1' || text[2]!=0x03a9 || text[3])) return 5;
    return PRINT("Win64 viewer closed\n") ? 0 : 6;
}
