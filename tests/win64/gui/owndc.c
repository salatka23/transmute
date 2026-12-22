// Window device contexts: a CS_OWNDC window keeps one with its state, others
// get a fresh one each time. Also what a display context can do.
#include "api.h"
typedef u64 (*wndproc)(handle,u32,u64,u64);
typedef struct {
    u32 style; wndproc proc; int class_extra,window_extra;
    handle instance,icon,cursor,background; const void *menu,*name;
} window_class;
typedef struct { int l,t,r,b; } rect;
typedef struct { handle dc; int erase; rect area; int pad[10]; } paint;
IMPORT u16 RegisterClassW(const window_class*);
IMPORT u64 DefWindowProcW(handle,u32,u64,u64);
IMPORT handle CreateWindowExW(u32,const u16*,const u16*,u32,int,int,int,int,handle,handle,handle,handle);
IMPORT int DestroyWindow(handle);
IMPORT handle GetDC(handle);
IMPORT handle GetWindowDC(handle);
IMPORT int ReleaseDC(handle,handle);
IMPORT handle BeginPaint(handle,paint*);
IMPORT int EndPaint(handle,const paint*);
IMPORT int InvalidateRect(handle,const rect*,int);
IMPORT int MoveWindow(handle,int,int,int,int,int);
IMPORT u32 SetTextColor(handle,u32);
IMPORT int GetClipBox(handle,rect*);
IMPORT int GetDeviceCaps(handle,int);
IMPORT handle CreateCompatibleDC(handle);
IMPORT int DeleteDC(handle);

static handle open(const u16* name,u32 style) {
    const window_class k={style,DefWindowProcW,0,0,GetModuleHandleW(0),0,0,0,0,name};
    return RegisterClassW(&k) ? CreateWindowExW(0,name,W(""),0x90000000u,0,0,100,80,0,0,k.instance,0) : 0;
}
static int clip(handle dc,int l,int t,int r,int b) {
    rect at={-1,-1,-1,-1};
    GetClipBox(dc,&at);
    return at.l==l && at.t==t && at.r==r && at.b==b;
}

int entry(void) {
    const handle own=open(W("own"),0x20),plain=open(W("plain"),0);
    if (!own || !plain) return 1;
    paint ps;
    const handle dc=GetDC(own);
    if (!dc || SetTextColor(dc,0x123456) || !ReleaseDC(own,dc) || GetDC(own)!=dc || SetTextColor(dc,0x654321)!=0x123456) return 2;
    if (!ReleaseDC(plain,dc) || !ReleaseDC(own,dc) || !DeleteDC(dc) || GetDeviceCaps(dc,8)<=0) return 3;
    // Painting narrows it to what needs paint, and gives it back whole.
    static const rect part={10,20,30,40};
    BeginPaint(own,&ps); EndPaint(own,&ps);
    InvalidateRect(own,&part,0);
    if (BeginPaint(own,&ps)!=dc || !clip(dc,10,20,30,40) || SetTextColor(dc,1)!=0x654321) return 4;
    if (!EndPaint(own,&ps) || !clip(dc,0,0,100,80)) return 5;
    if (!MoveWindow(own,0,0,50,60,0) || !clip(dc,0,0,50,60)) return 6;
    const handle frame=GetWindowDC(own);
    if (!frame || frame==dc || !ReleaseDC(own,frame) || GetDeviceCaps(frame,8)) return 7;
    // Common contexts start over, and go whichever way they are given back.
    handle common=GetDC(plain);
    if (!common || SetTextColor(common,0x123456) || !ReleaseDC(0,common) || ReleaseDC(plain,common)) return 8;
    common=GetDC(plain);
    if (!common || SetTextColor(common,1) || !DeleteDC(common) || ReleaseDC(plain,common)) return 9;
    // The screen is a raster display that can do everything GDI knows.
    const handle screen=GetDC(0),memory=CreateCompatibleDC(screen);
    if (GetDeviceCaps(screen,38)!=0x7e99 || GetDeviceCaps(memory,38)!=0x7e99 || GetDeviceCaps(memory,12)!=32) return 10;
    SetLastError(0);
    if (!DeleteDC(memory) || GetDeviceCaps(memory,38) || GetLastError()!=6 || !ReleaseDC(0,screen)) return 11;
    if (!DestroyWindow(own) || GetDeviceCaps(dc,8) || !DestroyWindow(plain)) return 12;
    return PRINT("window device contexts OK\n") ? 0 : 13;
}
