#include "api.h"

typedef struct { int x,y; } point;
typedef struct { u32 size,flags; handle window; u32 hover; } tracking;
typedef struct { handle window; u32 id; u64 w,l; u32 time; int x,y; u32 reserved; } message;
_Static_assert(sizeof(tracking) == 24, "Win64 TRACKMOUSEEVENT");

IMPORT handle CreateWindowExW(u32,const u16*,const u16*,u32,int,int,int,int,handle,handle,handle,handle);
IMPORT int DestroyWindow(handle);
IMPORT handle GetDC(handle);
IMPORT int ReleaseDC(handle,handle);
IMPORT int PeekMessageW(message*,handle,u32,u32,u32);
IMPORT int TrackMouseEvent(tracking*);
IMPORT int _TrackMouseEvent(tracking*);
IMPORT void InitCommonControlsOrdinal(void);
IMPORT u32 LoadIconWithScaleDown(handle,const u16*,int,int,handle*);
IMPORT int DestroyIcon(handle);
IMPORT handle CreateBitmap(int,int,u32,u32,const void*);
IMPORT int DeleteObject(handle);
IMPORT u32 GetPixel(handle,int,int);
IMPORT int PatBlt(handle,int,int,int,int,u32);
IMPORT handle ImageList_Create(int,int,u32,int,int);
IMPORT int ImageList_Add(handle,handle,handle);
IMPORT int ImageList_GetImageCount(handle);
IMPORT int ImageList_Destroy(handle);
IMPORT int ImageList_BeginDrag(handle,int,int,int);
IMPORT int ImageList_DragEnter(handle,int,int);
IMPORT int ImageList_DragLeave(handle);
IMPORT int ImageList_DragMove(int,int);
IMPORT int ImageList_DragShowNolock(int);
IMPORT handle ImageList_GetDragImage(point*,point*);
IMPORT void ImageList_EndDrag(void);

static const u32 pixels[] = {0xff0000,0xff0000,0xff0000,0xff0000};
int entry(void) {
    InitCommonControlsOrdinal();
    handle icon=0;
    if (LoadIconWithScaleDown(0,(const u16*)32512,16,16,&icon) || !icon || !DestroyIcon(icon)) return 1;
    handle h=CreateWindowExW(0,W("Static"),W("Drop"),0x90000000,100,100,64,48,0,0,GetModuleHandleW(0),0);
    handle dc=GetDC(h);
    if (!h || !dc || !PatBlt(dc,0,0,64,48,0xff0062)) return 2;
    handle bm=CreateBitmap(2,2,1,32,pixels);
    handle list=ImageList_Create(2,2,32,1,1);
    if (!bm || !list || ImageList_Add(list,bm,0) || !DeleteObject(bm) ||
        ImageList_BeginDrag(list,1,1,1) || !ImageList_BeginDrag(list,0,1,1) ||
        !ImageList_Destroy(list)) return 3;
    point p,hot;
    if (!ImageList_DragEnter(h,6,7)) return 4;
    handle drag=ImageList_GetDragImage(&p,&hot);
    if (!drag || ImageList_GetImageCount(drag) != 1 || hot.x != 1 || hot.y != 1 ||
        GetPixel(dc,5,6) != 255 || GetPixel(dc,7,7) != 0xffffff) return 5;
    if (!ImageList_DragMove(21,24) || GetPixel(dc,5,6) != 0xffffff || GetPixel(dc,20,23) != 255 ||
        !ImageList_DragShowNolock(0) || GetPixel(dc,20,23) != 0xffffff ||
        !ImageList_DragShowNolock(1) || GetPixel(dc,21,24) != 255) return 6;
    if (!ImageList_DragMove(0,0) || GetPixel(dc,0,0) != 255 || GetPixel(dc,1,0) != 0xffffff ||
        !ImageList_DragLeave(h) || GetPixel(dc,0,0) != 0xffffff) return 7;
    ImageList_EndDrag();
    if (ImageList_GetDragImage(0,0)) return 8;
    tracking t={24,2,h,0};
    message m;
    // The guest pointer is parked at (0,0), outside this test window.
    if (!TrackMouseEvent(&t) || !PeekMessageW(&m,h,0x2a3,0x2a3,1) || m.id != 0x2a3) return 9;
    t.flags=0x40000000;
    if (!_TrackMouseEvent(&t) || t.flags) return 10;
    t.size=16;
    if (TrackMouseEvent(&t)) return 11;
    if (!ReleaseDC(h,dc) || !DestroyWindow(h)) return 12;
    return PRINT("GUI private drag and mouse tracking OK\n") ? 0 : 13;
}
