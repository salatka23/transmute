#include "api.h"

typedef struct { int icon; u32 x,y; handle mask,color; } icon_info;
typedef struct { int x,y; } point;
_Static_assert(sizeof(icon_info) == 32, "Win64 ICONINFO layout");

IMPORT handle GetDC(handle);
IMPORT int ReleaseDC(handle,handle);
IMPORT handle CreateCompatibleDC(handle);
IMPORT int DeleteDC(handle);
IMPORT handle CreateCompatibleBitmap(handle,int,int);
IMPORT handle SelectObject(handle,handle);
IMPORT int DeleteObject(handle);
IMPORT u32 GetPixel(handle,int,int);
IMPORT int PatBlt(handle,int,int,int,int,u32);
IMPORT handle LoadImageW(handle,const u16*,u32,int,int,u32);
IMPORT handle LoadIconW(handle,const u16*);
IMPORT u32 LoadIconWithScaleDown(handle,const u16*,int,int,handle*);
IMPORT int GetIconInfo(handle,icon_info*);
IMPORT handle CreateIconIndirect(const icon_info*);
IMPORT int DestroyIcon(handle);
IMPORT int DrawIconEx(handle,int,int,handle,int,int,u32,handle,u32);
IMPORT handle LoadCursorW(handle,const u16*);
IMPORT int DestroyCursor(handle);
IMPORT handle SetCursor(handle);
IMPORT handle GetCursor(void);
IMPORT int GetCursorPos(point*);
IMPORT int ShowCursor(int);
IMPORT u32 GetModuleFileNameW(handle,u16*,u32);
IMPORT handle ExtractIconW(handle,const u16*,u32);
IMPORT u32 ExtractIconExW(const u16*,int,handle*,handle*,u32);

enum { RED=0x0000ff, GREEN=0x00ff00, BLUE=0xff0000, WHITE=0xffffff, WHITENESS=0xff0062, GROUPS=7 };
#define ID(n) ((const u16*)(u64)(n))

int entry(void) {
    handle self = GetModuleHandleW(0);
    handle shared = LoadIconW(self,ID(100));
    if (!shared || LoadIconW(self,ID(100)) != shared || LoadIconW(self,ID(101))) return 1;
    handle screen = GetDC(0), b = CreateCompatibleDC(screen);
    handle target = CreateCompatibleBitmap(screen,4,2);
    handle old = SelectObject(b,target);
    if (!screen || !b || !target || !old) return 2;
    handle small = LoadImageW(self,ID(100),1,2,2,0);
    icon_info details;
    if (!small || !GetIconInfo(small,&details) || !details.icon || !details.mask || !details.color ||
        !DestroyIcon(small)) return 3;
    handle clone = CreateIconIndirect(&details);
    if (!clone || !DeleteObject(details.mask) || !DeleteObject(details.color) ||
        !PatBlt(b,0,0,4,2,WHITENESS) || !DrawIconEx(b,0,0,shared,2,2,0,0,3) ||
        !DrawIconEx(b,2,0,clone,2,2,0,0,3) || !DestroyIcon(clone) ||
        GetPixel(b,0,0) != WHITE || GetPixel(b,1,0) != RED || GetPixel(b,0,1) != GREEN ||
        GetPixel(b,1,1) != BLUE || GetPixel(b,2,0) != WHITE || GetPixel(b,3,1) != BLUE) return 4;
    handle arrow = LoadCursorW(0,ID(32512)), ibeam = LoadCursorW(0,ID(32513));
    if (!arrow || !ibeam || arrow == ibeam || arrow != LoadCursorW(0,ID(32512)) ||
        LoadCursorW(0,ID(1234)) || LoadImageW(0,W("unused"),1,0,0,0x10)) return 5;
    handle previous = SetCursor(arrow);
    if (GetCursor() != arrow || SetCursor(ibeam) != arrow || GetCursor() != ibeam ||
        SetCursor(previous) != ibeam || GetCursor() != previous) return 6;
    int display = ShowCursor(0);
    if (ShowCursor(1) != display + 1) return 7;
    point p, q;
    if (!GetCursorPos(&p) || !GetCursorPos(&q) || p.x != q.x || p.y != q.y) return 8;
    if (!GetIconInfo(shared,&details)) return 9;
    details.icon = 0; details.x = 2; details.y = 3;
    handle cursor = CreateIconIndirect(&details);
    if (!cursor || !DeleteObject(details.color) || !DeleteObject(details.mask) ||
        !GetIconInfo(cursor,&details) || details.icon || details.x != 2 || details.y != 3 ||
        !DeleteObject(details.color) || !DeleteObject(details.mask) || !DestroyCursor(cursor)) return 10;
    // PNG RT_ICONs use a single top-down straight RGBA image with no AND
    // mask. A 128/255 green source over white must produce (127,255,127).
    handle png, direct = LoadImageW(self,ID(102),1,16,16,0);
    if (!direct || LoadIconWithScaleDown(self,ID(102),16,16,&png) || !png) return 13;
    if (!PatBlt(b,0,0,4,2,WHITENESS) || !DrawIconEx(b,0,0,direct,2,2,0,0,3) ||
        !DrawIconEx(b,2,0,png,2,2,0,0,3) || !DestroyIcon(png) || !DestroyIcon(direct)) return 14;
    for (int x = 0; x < 4; x += 2)
        if (GetPixel(b,x,0) != WHITE || GetPixel(b,x+1,0) != RED ||
            GetPixel(b,x,1) != 0x7fff7f || GetPixel(b,x+1,1) != BLUE) return 15;
    for (int i = 103; i <= 105; ++i) {
        png = (handle)1;
        if (!LoadIconWithScaleDown(self,ID(i),16,16,&png) || png ||
            LoadImageW(self,ID(i),1,16,16,0)) return 16;
    }
    // The closer 2x2 DIB contains opaque green, so this also proves that
    // LoadIconWithScaleDown chose to reduce the larger PNG rather than enlarge.
    if (LoadIconWithScaleDown(self,ID(106),4,4,&png) || !png ||
        !PatBlt(b,0,0,4,2,WHITENESS) || !DrawIconEx(b,0,0,png,2,2,0,0,3) ||
        GetPixel(b,0,1) != 0x7fff7f || !DestroyIcon(png)) return 17;
    // The shell reads the same groups from the file, by position or -identifier.
    u16 path[260];
    handle large[2] = {0}, little[2] = {0};
    if (!GetModuleFileNameW(0,path,260) || (u64)ExtractIconW(self,path,-1u) != GROUPS ||
        ExtractIconExW(path,-1,0,0,0) != GROUPS || ExtractIconExW(path,0,large,little,1) != 1 ||
        !DestroyIcon(large[0]) || !DestroyIcon(little[0]) || ExtractIconW(self,path,GROUPS) ||
        ExtractIconW(self,path,-101u) || !(large[0] = ExtractIconW(self,path,-102u))) return 18;
    if (!PatBlt(b,0,0,4,2,WHITENESS) || !DrawIconEx(b,0,0,large[0],2,2,0,0,3) ||
        GetPixel(b,0,1) != 0x7fff7f || !DestroyIcon(large[0]) ||
        ExtractIconExW(W("C:\\absent.dll"),0,large,0,1) != -1u) return 19;
    if (SelectObject(b,old) != target || !DeleteObject(target) || !DeleteDC(b) || !ReleaseDC(0,screen))
        return 11;
    return PRINT("GUI icons and guest cursors OK\n") ? 0 : 12;
}
