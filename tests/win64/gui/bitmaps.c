#include "api.h"

typedef struct {
    u32 size;
    int width, height;
    u16 planes, depth;
    u32 compression, length;
    int xres, yres;
    u32 colors, important;
} header;
typedef struct {
    int type, width, height, stride;
    u16 planes, depth;
    void* bits;
} bitmap;
typedef struct {
    bitmap bm;
    header info;
    u32 masks[3];
    handle section;
    u32 offset;
} dib;
_Static_assert(sizeof(bitmap) == 32 && sizeof(header) == 40 && sizeof(dib) == 104, "Win64 bitmap layout");

IMPORT handle GetDC(handle);
IMPORT int ReleaseDC(handle,handle);
IMPORT handle CreateCompatibleDC(handle);
IMPORT int DeleteDC(handle);
IMPORT handle CreateCompatibleBitmap(handle,int,int);
IMPORT handle CreateBitmap(int,int,u32,u32,const void*);
IMPORT handle CreateDIBSection(handle,const header*,u32,void**,handle,u32);
IMPORT int GetDIBits(handle,handle,u32,u32,void*,header*,u32);
IMPORT int SetDIBits(handle,handle,u32,u32,const void*,const header*,u32);
IMPORT int GdiFlush(void);
IMPORT handle SelectObject(handle,handle);
IMPORT int GetObjectW(handle,int,void*);
IMPORT int DeleteObject(handle);
IMPORT u32 GetPixel(handle,int,int);
IMPORT u32 SetPixel(handle,int,int,u32);
IMPORT int BitBlt(handle,int,int,int,int,handle,int,int,u32);
IMPORT int StretchBlt(handle,int,int,int,int,handle,int,int,int,int,u32);
IMPORT int GdiAlphaBlend(handle,int,int,int,int,handle,int,int,int,int,u32);
IMPORT int SetStretchBltMode(handle,int);
IMPORT int PatBlt(handle,int,int,int,int,u32);
IMPORT int StretchDIBits(handle,int,int,int,int,int,int,int,int,const void*,const header*,u32,u32);
IMPORT handle LoadBitmapW(handle,const u16*);
IMPORT handle LoadImageW(handle,const u16*,u32,int,int,u32);
IMPORT int DestroyIcon(handle);
IMPORT int DrawIconEx(handle,int,int,handle,int,int,u32,handle,u32);
IMPORT handle ImageList_Create(int,int,u32,int,int);
IMPORT int ImageList_Add(handle,handle,handle);
IMPORT int ImageList_AddMasked(handle,handle,u32);
IMPORT int ImageList_GetImageCount(handle);
IMPORT int ImageList_GetIconSize(handle,int*,int*);
IMPORT int ImageList_SetIconSize(handle,int,int);
IMPORT handle ImageList_GetIcon(handle,int,u32);
IMPORT int ImageList_ReplaceIcon(handle,int,handle);
IMPORT int ImageList_Draw(handle,int,handle,int,int,u32);
IMPORT int ImageList_Remove(handle,int);
IMPORT int ImageList_Destroy(handle);

enum { RED=0x0000ff, GREEN=0x00ff00, BLUE=0xff0000, WHITE=0xffffff, MAGENTA=0xff00ff,
       COPY=0xcc0020, BLACKNESS=0x42, WHITENESS=0xff0062 };
#define ID(n) ((const u16*)(u64)(n))

static header top = {40,4,-2,1,32}, bottom = {40,3,2,1,24}, bad = {40,4,2,1,32,1};
static header blend_target = {40,4,2,1,32};
static dib section;
static void *pixels, *rows;
static u32 copied[8];
static const u16 mask_bits[] = {0x0040,0x0080};

int entry(void) {
    handle self = GetModuleHandleW(0);
    handle screen = GetDC(0), a = CreateCompatibleDC(screen), b = CreateCompatibleDC(0);
    if (!screen || !a || !b || DeleteDC(screen) || ReleaseDC(0,a)) return 1;
    if (CreateDIBSection(screen,&bad,0,&pixels,0,0) || pixels) return 2;
    handle source = CreateDIBSection(screen,&top,0,&pixels,0,0);
    handle target = CreateCompatibleBitmap(screen,4,2);
    if (!source || !pixels || !target || GetObjectW(source,sizeof(section),&section) != sizeof(section) ||
        section.bm.bits != pixels || section.bm.width != 4 || section.bm.height != 2 ||
        section.bm.depth != 32 || section.bm.stride != 16 || section.info.size != 40) return 3;
    handle old_a = SelectObject(a,source), old_b = SelectObject(b,target);
    if (!old_a || !old_b || SelectObject(b,source) || SelectObject(screen,target)) return 4;
    ((u32*)pixels)[0] = 0xff0000; // BI_RGB is stored BGR, independent of COLORREF.
    ((u32*)pixels)[1] = 0x00ff00;
    ((u32*)pixels)[2] = 0x0000ff;
    if (GetPixel(a,0,0) != RED || GetPixel(a,2,0) != BLUE || SetPixel(a,3,1,0x563412) != 0x563412 ||
        !GdiFlush() || ((u32*)pixels)[7] != 0x123456) return 5;
    if (!BitBlt(b,0,0,4,2,a,0,0,COPY) || !BitBlt(b,1,0,3,1,b,0,0,COPY) ||
        GetPixel(b,1,0) != RED || GetPixel(b,2,0) != GREEN || GetPixel(b,3,0) != BLUE) return 6;
    if (!SetStretchBltMode(b,3) || !StretchBlt(b,0,0,4,2,a,0,0,2,1,COPY) ||
        GetPixel(b,1,1) != RED || GetPixel(b,2,0) != GREEN) return 7;
    if (SelectObject(b,old_b) != target || GetDIBits(screen,target,0,2,copied,&top,0) != 2 ||
        copied[0] != 0xff0000 || copied[7] != 0xff00) return 8;
    copied[4] = 0x010203;
    if (SetDIBits(screen,target,0,2,copied,&top,0) != 2 || SelectObject(b,target) != old_b ||
        GetPixel(b,0,1) != 0x030201) return 9;
    if (StretchDIBits(b,0,0,4,2,0,0,4,2,pixels,&top,0,COPY) != 2 || GetPixel(b,3,1) != 0x563412)
        return 10;
    // BLENDFUNCTION is passed by value. Source pixels are premultiplied
    // BGRA. Blend half-red over blue into a bottom-up guest DIB.
    handle over = CreateDIBSection(screen,&blend_target,0,&rows,0,0);
    if (!over || !rows || SelectObject(b,over)!=target) return 25;
    ((u32*)pixels)[0] = 0x80800000;
    ((u32*)pixels)[1] = 0;
    ((u32*)pixels)[2] = 0x00ff0000;
    u32* dst=(u32*)rows;
    dst[4]=dst[5]=dst[6]=dst[7]=0xff0000ff;
    dst[0]=0xff0000ff;
    dst[1]=0xffffffff;
    dst[2]=0x20100000;
    dst[3]=0x40102030;
    if (!GdiAlphaBlend(b,0,0,4,1,a,0,0,2,1,0x01ff0000) ||
        dst[4]!=0xff80007f || dst[5]!=0xff80007f || dst[6]!=0xff0000ff ||
        dst[7]!=0xff0000ff || GetPixel(b,1,0)!=0x7f0080) return 26;
    if (!GdiAlphaBlend(b,0,1,1,1,a,0,0,1,1,0x01800000) || dst[0]!=0xff4000bf ||
        !GdiAlphaBlend(b,1,1,1,1,a,2,0,1,1,0x00800000) || dst[1]!=0xffff7f7f ||
        !GdiAlphaBlend(b,2,1,1,1,a,0,0,1,1,0x01ff0000) || dst[2]!=0x90880000 ||
        !GdiAlphaBlend(b,3,1,1,1,a,0,0,1,1,0) || dst[3]!=0x40102030) return 27;
    if (GdiAlphaBlend(b,0,0,-1,1,a,0,0,1,1,0x00ff0000) ||
        GdiAlphaBlend(b,0,0,1,1,a,4,0,1,1,0x00ff0000) ||
        GdiAlphaBlend(b,0,0,2,1,b,1,0,2,1,0x00ff0000) ||
        GdiAlphaBlend(b,0,0,1,1,a,0,0,1,1,0x00ff0001) ||
        dst[4]!=0xff80007f || SelectObject(b,target)!=over || !DeleteObject(over)) return 28;
    // DDBs have no addressable guest pixels. Exercise their private alpha
    // planes through CreateBitmap, SetDIBits and GetDIBits, then an ordinary
    // GDI overwrite which clears alpha for only one pixel.
    handle ddb=CreateBitmap(4,2,1,32,pixels);
    copied[0]=copied[1]=0xff0000ff;
    if (!ddb || SelectObject(a,ddb)!=source || SelectObject(b,old_b)!=target ||
        SetDIBits(screen,target,0,1,copied,&top,0)!=1 || SelectObject(b,target)!=old_b ||
        !GdiAlphaBlend(b,0,0,2,1,a,0,0,1,1,0x01ff0000) || SetPixel(b,1,0,RED)!=RED ||
        SelectObject(b,old_b)!=target || GetDIBits(screen,target,0,1,copied,&top,0)!=1 ||
        copied[0]!=0xff80007f || copied[1]!=0x00ff0000 || SelectObject(b,target)!=old_b ||
        SelectObject(a,source)!=ddb || !DeleteObject(ddb)) return 30;
    handle padded = CreateDIBSection(screen,&bottom,0,&rows,0,0);
    if (!padded || !rows || SelectObject(a,padded) != source) return 11;
    if (GdiAlphaBlend(b,0,0,1,1,a,0,0,1,1,0x01ff0000)) return 29;
    ((u8*)rows)[9] = 0x66;
    ((u8*)rows)[12] = 0xff; // Second stored row is first displayed row.
    if (GetPixel(a,0,0) != BLUE || !PatBlt(a,0,1,3,1,WHITENESS) || !GdiFlush() ||
        ((u8*)rows)[0] != 255 || ((u8*)rows)[8] != 255 || ((u8*)rows)[9] != 0x66 ||
        ((u8*)rows)[12] != 255) return 12;
    if (SelectObject(a,old_a) != padded || !DeleteObject(padded) || !DeleteObject(source)) return 13;
    if (LoadBitmapW(self,ID(6)) || LoadBitmapW(self,ID(7)) || LoadBitmapW(self,ID(8))) return 14;
    handle strip = LoadBitmapW(self,ID(5));
    if (!strip || SelectObject(a,strip) != old_a || GetPixel(a,0,0) != MAGENTA ||
        GetPixel(a,1,0) != RED || GetPixel(a,0,1) != GREEN || GetPixel(a,1,1) != BLUE) return 15;
    if (SelectObject(a,old_a) != strip) return 16;
    handle list = ImageList_Create(2,2,9,0,1); // ILC_MASK | ILC_COLOR8
    int w=0,h=0;
    if (!list || !ImageList_GetIconSize(list,&w,&h) || w!=2 || h!=2 ||
        ImageList_AddMasked(list,strip,MAGENTA) != 0 || !DeleteObject(strip) ||
        ImageList_GetImageCount(list) != 2) return 17;
    if (!PatBlt(b,0,0,4,2,WHITENESS) || !ImageList_Draw(list,0,b,0,0,1) ||
        !ImageList_Draw(list,1,b,2,0,1) || GetPixel(b,0,0) != WHITE || GetPixel(b,1,0) != RED ||
        GetPixel(b,2,0) != BLUE || GetPixel(b,3,0) != GREEN || GetPixel(b,2,1) != WHITE) return 18;
    handle icon = ImageList_GetIcon(list,1,1);
    if (!icon || ImageList_ReplaceIcon(list,-1,icon) != 2 || !ImageList_Remove(list,0) ||
        !PatBlt(b,0,0,4,2,BLACKNESS) || !DrawIconEx(b,0,0,icon,2,2,0,0,3) ||
        GetPixel(b,0,0) != BLUE || GetPixel(b,0,1) != 0 || !DestroyIcon(icon)) return 19;
    if (!ImageList_SetIconSize(list,2,2) || ImageList_GetImageCount(list) != 0) return 20;
    handle image = LoadImageW(self,ID(5),0,2,2,0);
    handle mask = CreateBitmap(2,2,1,1,mask_bits);
    if (!image || !mask || ImageList_Add(list,image,mask) != 0 || !DeleteObject(image) ||
        !DeleteObject(mask) || !PatBlt(b,0,0,4,2,WHITENESS) || !ImageList_Draw(list,0,b,0,0,1) ||
        GetPixel(b,1,0) != WHITE || GetPixel(b,0,1) != WHITE) return 21;
    if (!ImageList_Remove(list,-1) || !ImageList_Destroy(list) || ImageList_Draw(list,0,b,0,0,1))
        return 22;
    // A DIB section keeps the fourth byte of the resource's pixels.
    image = LoadImageW(self,ID(9),0,0,0,0x2000);
    if (!image || GetObjectW(image,sizeof(section),&section) != sizeof(section) || !section.bm.bits ||
        ((u32*)section.bm.bits)[0] != 0x80112233 || ((u32*)section.bm.bits)[1] != 0x445566 ||
        ((u32*)section.bm.bits)[3] != 0x01aabbcc || !DeleteObject(image)) return 30;
    // LR_LOADTRANSPARENT, LR_LOADMAP3DCOLORS and both.
    static const u32 flags[] = {0x20,0x1000,0x1020};
    static const u32 expected[][4] = {{WHITE,0xc0c0c0,0x808080,BLUE},{MAGENTA,0xf0f0f0,0xa0a0a0,BLUE},
                                      {0xf0f0f0,0xf0f0f0,0xa0a0a0,BLUE}};
    for (int i = 0; i < 3; ++i) {
        image = LoadImageW(self,ID(10),0,0,0,flags[i]);
        if (!image || SelectObject(a,image) != old_a) return 31;
        for (int x = 0; x < 4; ++x) if (GetPixel(a,x,0) != expected[i][x]) return 32 + i;
        if (SelectObject(a,old_a) != image || !DeleteObject(image)) return 35;
    }
    if (SelectObject(b,old_b) != target || !DeleteObject(target) || !DeleteDC(a) || !DeleteDC(b) ||
        !ReleaseDC(0,screen)) return 23;
    return PRINT("GUI bitmaps and image lists OK\n") ? 0 : 24;
}
