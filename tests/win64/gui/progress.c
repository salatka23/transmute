#include "api.h"

typedef struct { handle window; u32 id; u64 w,l; u32 time; int x,y; u32 tail; } message;
typedef struct { int low,high; } range;
IMPORT int InitCommonControlsEx(const u32*);
IMPORT handle CreateWindowExW(u32,const u16*,const u16*,u32,int,int,int,int,handle,handle,handle,handle);
IMPORT int DestroyWindow(handle);
IMPORT u64 SendMessageW(handle,u32,u64,u64);
IMPORT handle GetDC(handle);
IMPORT int ReleaseDC(handle,handle);
IMPORT u32 GetPixel(handle,int,int);
IMPORT u64 SetTimer(handle,u64,u32,handle);
IMPORT int KillTimer(handle,u64);
IMPORT int GetMessageW(message*,handle,u32,u32);
IMPORT u64 DispatchMessageW(const message*);

#define PB(n,w,l) SendMessageW(bar,0x400+(n),(u64)(w),(u64)(l))
#define PAPER 0x112233u
#define INK 0x445566u
#define DEFAULT 0xff000000u
static const u32 classes[]={8,0x20};
static handle self,parent,bar;

static handle create(unsigned id,unsigned style,int width,int height) {
    return CreateWindowExW(0,W("msctls_progress32"),0,0x50000000|style,0,0,width,height,
                           parent,(handle)(u64)id,self,0);
}

static int paint(int vertical) {
    if ((u32)PB(9,0,INK)!=DEFAULT || PB(15,0,0)!=INK ||
        (u32)SendMessageW(bar,0x2001,0,PAPER)!=DEFAULT || PB(14,0,0)!=PAPER) return 0;
    PB(2,50,0);
    SendMessageW(bar,15,0,0);
    handle dc=GetDC(bar);
    if (!dc) return 0;
    u32 a=GetPixel(dc,vertical ? 10 : 25,vertical ? 75 : 10);
    u32 b=GetPixel(dc,vertical ? 10 : 75,vertical ? 25 : 10);
    return ReleaseDC(bar,dc) && a==INK && b==PAPER;
}

int entry(void) {
    self=GetModuleHandleW(0);
    if (!InitCommonControlsEx(classes)) return 1;
    parent=CreateWindowExW(0,W("Static"),0,0x90000000,0,0,140,130,0,0,self,0);
    bar=create(1,1,100,20);
    if (!parent || !bar) return 2;
    range r;
    if (PB(7,1,&r) || r.low || r.high!=100 || PB(7,0,0)!=100 ||
        PB(8,0,0) || PB(13,0,0)!=10 || PB(17,0,0)!=1) return 3;
    if (PB(2,80,0) || PB(3,27,0)!=80 || PB(8,0,0)!=100 || PB(3,-150,0)!=100 ||
        PB(8,0,0) || PB(4,17,0)!=10 || PB(5,0,0) || PB(8,0,0)!=17) return 4;
    if (PB(2,89,0)!=17 || PB(5,0,0)!=89 || PB(8,0,0)) return 13;
    if ((u32)PB(1,0,(90u<<16)|20u)!=(100u<<16) || PB(8,0,0)!=20 ||
        (u32)PB(6,123456,2000000000)!=(90u<<16|20u) || PB(7,1,&r)!=123456 ||
        r.low!=123456 || r.high!=2000000000 || PB(8,0,0)!=123456) return 5;
    // Clamp in signed 64-bit arithmetic before truncating to the Win32 field.
    if (PB(3,0x7fffffff,0)!=123456 || PB(8,0,0)!=2000000000 ||
        PB(3,0x80000000u,0)!=2000000000 || PB(8,0,0)!=123456 ||
        (u32)PB(6,0,100)!=((u32)2000000000<<16|(123456&0xffff))) return 6;
    if (PB(16,2,0)!=1 || PB(17,0,0)!=2 || PB(16,3,0)!=2 || PB(16,1,0)!=3 ||
        !paint(0) || !DestroyWindow(bar)) return 7;
    bar=create(2,5,20,100);
    if (!bar || !paint(1) || !DestroyWindow(bar)) return 8;
    bar=create(3,8,100,20);
    if (!bar || !SetTimer(bar,0x3333,500,0) || !PB(10,1,20)) return 9;
    if ((u32)PB(9,0,INK)!=DEFAULT || (u32)SendMessageW(bar,0x2001,0,PAPER)!=DEFAULT) return 14;
    SendMessageW(bar,15,0,0);
    handle dc=GetDC(bar);
    if (!dc || GetPixel(dc,1,7)!=INK || !ReleaseDC(bar,dc)) return 15;
    message m;
    if (GetMessageW(&m,bar,0x113,0x113)!=1 || m.window!=bar || m.w==0x3333) return 10;
    DispatchMessageW(&m);
    SendMessageW(bar,15,0,0);
    dc=GetDC(bar);
    if (!dc || GetPixel(dc,1,7)!=PAPER || GetPixel(dc,9,7)!=INK || !ReleaseDC(bar,dc)) return 16;
    if (!PB(10,0,0) || !KillTimer(bar,0x3333) || !DestroyWindow(parent)) return 11;
    return PRINT("GUI progress bars OK\n") ? 0 : 12;
}
