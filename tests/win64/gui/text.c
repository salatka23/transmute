#include "api.h"

typedef struct { int x,y; } point;
typedef struct { int left,top,right,bottom; } rect;
IMPORT handle GetDC(handle);
IMPORT int ReleaseDC(handle,handle);
IMPORT handle CreateCompatibleDC(handle);
IMPORT int DeleteDC(handle);
IMPORT handle CreateCompatibleBitmap(handle,int,int);
IMPORT handle SelectObject(handle,handle);
IMPORT int DeleteObject(handle);
IMPORT u32 SetTextAlign(handle,u32);
IMPORT u32 GetTextAlign(handle);
IMPORT int MoveToEx(handle,int,int,point*);
IMPORT int GetCurrentPositionEx(handle,point*);
IMPORT int SaveDC(handle);
IMPORT int RestoreDC(handle,int);
IMPORT int SetROP2(handle,int);
IMPORT int GetROP2(handle);

typedef struct { u32 size; int tab,left,right; u32 drawn; } draw_params;
IMPORT u32 SetTextColor(handle,u32);
IMPORT u32 SetBkColor(handle,u32);
IMPORT int SetBkMode(handle,int);
IMPORT u32 GetPixel(handle,int,int);
IMPORT int TextOutW(handle,int,int,const u16*,int);
IMPORT int ExtTextOutW(handle,int,int,u32,const rect*,const u16*,u32,const int*);
IMPORT int ExtTextOutA(handle,int,int,u32,const rect*,const char*,u32,const int*);
IMPORT int GetTextExtentPoint32W(handle,const u16*,int,point*);
IMPORT int GetTextExtentExPointA(handle,const char*,int,int,int*,int*,point*);
IMPORT int DrawTextW(handle,const u16*,int,rect*,u32);
IMPORT int DrawTextExW(handle,u16*,int,rect*,u32,draw_params*);
static const rect patch = {7,8,121,52};
static const int advances[] = {17,23};
static const int vertical[] = {11,2,13,-1};
static u16 caption[] = {'&','A','&','&','B',0};
static draw_params params = {20,0,3,7,0};

int entry(void) {
    handle screen = GetDC(0), dc = CreateCompatibleDC(screen);
    handle image = CreateCompatibleBitmap(screen,160,80), old = SelectObject(dc,image);
    if (!dc || !image || !old || SetTextAlign(dc,0x18) != 0 || GetTextAlign(dc) != 0x18 ||
        GetROP2(dc) != 13 || SetROP2(dc,7) != 13) return 1;
    point p;
    if (!MoveToEx(dc,10,40,&p) || p.x || p.y || !SaveDC(dc) ||
        SetTextAlign(dc,0x1f) != 0x18 || !MoveToEx(dc,20,7,0) || SetROP2(dc,9) != 7 ||
        !RestoreDC(dc,-1) || GetTextAlign(dc) != 0x18 || GetROP2(dc) != 7 ||
        !GetCurrentPositionEx(dc,&p) || p.x != 10 || p.y != 40) return 2;
    if (SetBkColor(dc,0x563412) != 0xffffff || !ExtTextOutW(dc,0,0,2,&patch,0,0,0) ||
        GetPixel(dc,7,8) != 0x563412 || GetPixel(dc,120,51) != 0x563412 ||
        GetPixel(dc,121,51) == 0x563412 || GetPixel(dc,6,8) == 0x563412) return 3;
    if (SetBkMode(dc,1) != 2 || SetTextAlign(dc,0x19) != 0x18 || SetTextColor(dc,0) ||
        !ExtTextOutW(dc,999,999,4,&patch,W("XX"),2,advances) ||
        !GetCurrentPositionEx(dc,&p) || p.x != 50 || p.y != 40) return 4;
    int ink=0;
    for (int y=24; y<40; ++y)
        for (int x=10; x<23; ++x) ink += GetPixel(dc,x,y) != 0x563412;
    if (!ink || GetPixel(dc,25,32) != 0x563412 ||
        !ExtTextOutA(dc,0,0,0x2004,&patch,"XX",2,vertical) ||
        !GetCurrentPositionEx(dc,&p) || p.x != 74 || p.y != 41) return 5;
    point size;
    if (!GetTextExtentPoint32W(dc,W("AB"),2,&size) || !TextOutW(dc,0,0,W("AB"),2) ||
        !GetCurrentPositionEx(dc,&p) || p.x != 74 + size.x || p.y != 41) return 6;
    int fit, widths[3];
    if (!GetTextExtentExPointA(dc,"A\xce\xa9",3,1000,&fit,widths,&p) ||
        fit != 3 || widths[1] != widths[2] || widths[2] != p.x || widths[0] <= 0) return 7;
    SetTextAlign(dc,0);
    rect box = {5,7,150,60};
    int height = DrawTextW(dc,W("AB"),-1,&box,0x420); // DT_CALCRECT | DT_SINGLELINE
    if (height != size.y || box.left != 5 || box.top != 7 || box.right != 5 + size.x ||
        box.bottom != 7 + size.y) return 8;
    box.right = 150;
    if (DrawTextW(dc,W("AB\r\nAB"),-1,&box,0x400) != 2 * height ||
        box.bottom != 7 + 2 * height || box.right != 5 + size.x) return 9;
    if (!GetTextExtentPoint32W(dc,W("A&B"),3,&size) ||
        DrawTextExW(dc,caption,-1,&box,0x420,&params) != height ||
        box.right != box.left + size.x + 10 || params.drawn != 5) return 10;
    box.left=10; box.top=10; box.right=110; box.bottom=50;
    if (!DrawTextW(dc,W("XX"),2,&box,0x25)) return 11;
    if (SelectObject(dc,old) != image || !DeleteObject(image) || !DeleteDC(dc) || !ReleaseDC(0,screen))
        return 12;
    return PRINT("GUI text alignment and clipping OK\n") ? 0 : 13;
}
