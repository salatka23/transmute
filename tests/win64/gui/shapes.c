// Region shapes are sampled at pixel centres: ellipses, rounded rectangles
// and polygons with both fill modes, RGNDATA round trips through
// ExtCreateRegion (with transforms), region painting, and window regions
// that clip window DCs and hit testing.
#include "api.h"

typedef u64 (*wndproc)(handle,u32,u64,u64);
typedef struct {
    u32 style; wndproc proc; int class_extra, window_extra;
    handle instance, icon, cursor, background; const u16 *menu_name, *class_name;
} window_class;
typedef struct { int left, top, right, bottom; } rect;
typedef struct { int x, y; } point;
typedef struct { u32 size, type, count, bytes; rect bound; } region_header;
typedef struct { float m11, m12, m21, m22, dx, dy; } xform;
typedef struct { u32 size; int width, height; u16 planes, depth; u32 compression, image_size; int xres, yres; u32 used, important; } bitmap_header;

IMPORT u16 RegisterClassW(const window_class*);
IMPORT handle CreateWindowExW(u32,const u16*,const u16*,u32,int,int,int,int,handle,handle,handle,handle);
IMPORT int DestroyWindow(handle);
IMPORT u64 DefWindowProcW(handle,u32,u64,u64);
IMPORT int ShowWindow(handle,int);
IMPORT int ClientToScreen(handle,point*);
IMPORT handle WindowFromPoint(point);
IMPORT handle GetDC(handle);
IMPORT int ReleaseDC(handle,handle);
IMPORT int FillRect(handle,const rect*,handle);
IMPORT int SetWindowRgn(handle,handle,int);
IMPORT int GetWindowRgn(handle,handle);
IMPORT int GetWindowRgnBox(handle,rect*);
IMPORT handle CreateRectRgn(int,int,int,int);
IMPORT handle CreateEllipticRgn(int,int,int,int);
IMPORT handle CreateEllipticRgnIndirect(const rect*);
IMPORT handle CreateRoundRectRgn(int,int,int,int,int,int);
IMPORT handle CreatePolygonRgn(const point*,int,int);
IMPORT handle CreatePolyPolygonRgn(const point*,const int*,int,int);
IMPORT int SetRectRgn(handle,int,int,int,int);
IMPORT int EqualRgn(handle,handle);
IMPORT u32 GetRegionData(handle,u32,void*);
IMPORT handle ExtCreateRegion(const xform*,u32,const void*);
IMPORT int GetRgnBox(handle,rect*);
IMPORT int PtInRegion(handle,int,int);
IMPORT int FillRgn(handle,handle,handle);
IMPORT int PaintRgn(handle,handle);
IMPORT int FrameRgn(handle,handle,handle,int,int);
IMPORT int InvertRgn(handle,handle);
IMPORT int DeleteObject(handle);
IMPORT handle CreateSolidBrush(u32);
IMPORT handle SelectObject(handle,handle);
IMPORT handle CreateCompatibleDC(handle);
IMPORT int DeleteDC(handle);
IMPORT handle CreateDIBSection(handle,const bitmap_header*,u32,void**,handle,u32);
IMPORT u32 GetPixel(handle,int,int);

enum { ALTERNATE = 1, WINDING = 2, COMPLEX = 3, SIMPLE = 2, RED = 0x0000ff, BLUE = 0xff0000, WHITE = 0xffffff };
static window_class cls;
static u8 data[4096];
static const point triangle[3] = {{0, 0}, {10, 0}, {0, 10}};
static const point star[5] = {{50, 0}, {79, 90}, {2, 35}, {97, 35}, {21, 90}};
static const point squares[8] = {{0, 0}, {10, 0}, {10, 10}, {0, 10}, {5, 5}, {15, 5}, {15, 15}, {5, 15}};
static const int square_counts[2] = {4, 4};

static u64 __stdcall proc(handle h, u32 id, u64 w, u64 l) { return DefWindowProcW(h, id, w, l); }
static int box_is(handle region, int l, int t, int r, int b) {
    rect box;
    GetRgnBox(region, &box);
    return box.left == l && box.top == t && box.right == r && box.bottom == b;
}

int entry(void) {
    // Ellipses include pixels whose centres are inside.
    handle ellipse = CreateEllipticRgn(0, 0, 10, 10);
    rect bounds = {0, 0, 10, 10};
    handle same = CreateEllipticRgnIndirect(&bounds);
    rect box;
    if (!ellipse || !same || GetRgnBox(ellipse, &box) != COMPLEX || !box_is(ellipse, 0, 0, 10, 10)) return 1;
    if (!PtInRegion(ellipse, 5, 5) || !PtInRegion(ellipse, 9, 5) || !PtInRegion(ellipse, 1, 1) ||
        PtInRegion(ellipse, 0, 0) || PtInRegion(ellipse, 0, 1) || PtInRegion(ellipse, 10, 5)) return 2;
    if (!EqualRgn(ellipse, same) || EqualRgn(ellipse, CreateRectRgn(0, 0, 10, 10))) return 3;

    handle rounded = CreateRoundRectRgn(0, 0, 20, 20, 6, 6);
    if (!rounded || PtInRegion(rounded, 0, 0) || !PtInRegion(rounded, 1, 0) || !PtInRegion(rounded, 10, 0) ||
        !PtInRegion(rounded, 0, 10) || PtInRegion(rounded, 19, 19) || !box_is(rounded, 0, 0, 20, 20)) return 4;

    // Polygons: a right triangle, a pentagram in both modes, overlapping squares.
    handle tri = CreatePolygonRgn(triangle, 3, ALTERNATE);
    if (!tri || !PtInRegion(tri, 1, 1) || PtInRegion(tri, 8, 8) || !box_is(tri, 0, 0, 9, 9)) return 5;
    handle odd = CreatePolygonRgn(star, 5, ALTERNATE), wound = CreatePolygonRgn(star, 5, WINDING);
    if (PtInRegion(odd, 50, 45) || !PtInRegion(wound, 50, 45) || !PtInRegion(odd, 50, 10) || !PtInRegion(wound, 50, 10)) return 6;
    handle pair = CreatePolyPolygonRgn(squares, square_counts, 2, ALTERNATE);
    handle joined = CreatePolyPolygonRgn(squares, square_counts, 2, WINDING);
    if (!PtInRegion(pair, 2, 2) || PtInRegion(pair, 7, 7) || !PtInRegion(pair, 12, 12) || !PtInRegion(joined, 7, 7)) return 7;
    if (CreatePolygonRgn(triangle, 3, 3) || GetLastError() != 87 || CreatePolygonRgn(triangle, 1, 1)) return 8;

    handle moved = CreateRectRgn(0, 0, 1, 1);
    if (!SetRectRgn(moved, 5, 5, 1, 1) || !box_is(moved, 1, 1, 5, 5) || GetRgnBox(moved, &box) != SIMPLE) return 9;

    // RGNDATA round trip, including a scale and a quarter turn.
    u32 size = GetRegionData(ellipse, 0, 0);
    region_header* header = (region_header*)data;
    if (size < 48 || size > sizeof(data) || GetRegionData(ellipse, size, data) != size) return 10;
    if (header->size != 32 || header->type != 1 || header->bytes != header->count * 16 || size != 32 + header->bytes ||
        header->bound.right != 10) return 11;
    if (GetRegionData(ellipse, size - 1, data) || GetLastError() != 234) return 12;
    GetRegionData(ellipse, size, data);
    handle copy = ExtCreateRegion(0, size, data);
    if (!copy || !EqualRgn(copy, ellipse)) return 13;
    xform twice = {2, 0, 0, 2, 1, 0};
    handle scaled = ExtCreateRegion(&twice, size, data);
    if (!scaled || !box_is(scaled, 1, 0, 21, 20) || !PtInRegion(scaled, 11, 10)) return 14;
    handle bar = CreateRectRgn(0, 0, 10, 4);
    size = GetRegionData(bar, sizeof(data), data);
    xform turn = {0, 1, -1, 0, 0, 0};
    handle turned = ExtCreateRegion(&turn, size, data);
    if (!turned || !box_is(turned, -4, 0, 0, 10) || !PtInRegion(turned, -1, 9)) return 15;
    if (ExtCreateRegion(0, size, 0) || GetLastError() != 87) return 16;
    header->size = 0;
    if (ExtCreateRegion(0, size, data)) return 16;

    // Painting regions on a memory DC.
    bitmap_header bh = {40, 32, -32, 1, 32, 0, 0, 0, 0, 0, 0};
    void* bits = 0;
    handle dc = CreateCompatibleDC(0);
    handle section = CreateDIBSection(dc, &bh, 0, &bits, 0, 0);
    handle old = SelectObject(dc, section);
    handle red = CreateSolidBrush(RED), blue = CreateSolidBrush(BLUE), white = CreateSolidBrush(WHITE);
    rect all = {0, 0, 32, 32};
    FillRect(dc, &all, white);
    if (!FillRgn(dc, ellipse, red) || GetPixel(dc, 5, 5) != RED || GetPixel(dc, 0, 0) != WHITE) return 17;
    handle frame = CreateRectRgn(12, 2, 22, 12);
    if (!FrameRgn(dc, frame, blue, 1, 1) || GetPixel(dc, 12, 5) != BLUE || GetPixel(dc, 21, 11) != BLUE ||
        GetPixel(dc, 15, 5) != WHITE || GetPixel(dc, 22, 5) != WHITE) return 18;
    if (!InvertRgn(dc, frame) || GetPixel(dc, 12, 5) != 0x00ffff || GetPixel(dc, 15, 5) != 0) return 19;
    SelectObject(dc, blue);
    if (!PaintRgn(dc, tri) || GetPixel(dc, 1, 1) != BLUE || GetPixel(dc, 8, 8) == BLUE) return 20;
    if (FillRgn(dc, (handle)0x1234, red) || FillRgn(dc, tri, (handle)0x1234)) return 21;
    SelectObject(dc, old);
    DeleteObject(section);
    DeleteDC(dc);

    // Window regions clip window DCs and hit testing; the system owns them.
    cls.proc = proc;
    cls.class_name = W("ShapedWindow");
    if (!RegisterClassW(&cls)) return 22;
    handle win = CreateWindowExW(0, W("ShapedWindow"), W("Shaped"), 0x90000000, 40, 40, 100, 100, 0, 0, 0, 0);
    if (!win) return 23;
    ShowWindow(win, 5);
    handle shape = CreateEllipticRgn(0, 0, 100, 100), probe = CreateRectRgn(0, 0, 0, 0);
    if (GetWindowRgn(win, probe) != 0) return 24;
    if (!SetWindowRgn(win, shape, 1)) return 25;
    if (GetWindowRgn(win, probe) != COMPLEX || !box_is(probe, 0, 0, 100, 100) || !PtInRegion(probe, 50, 50) ||
        PtInRegion(probe, 1, 1)) return 26;
    if (GetWindowRgnBox(win, &box) != COMPLEX || box.right != 100) return 27;
    if (DeleteObject(shape)) return 28; // consumed by SetWindowRgn
    point centre = {50, 50}, corner = {1, 1};
    ClientToScreen(win, &centre);
    ClientToScreen(win, &corner);
    if (WindowFromPoint(centre) != win || WindowFromPoint(corner) == win) return 29;
    handle wdc = GetDC(win);
    rect area = {0, 0, 100, 100};
    if (!wdc || !FillRect(wdc, &area, red) || GetPixel(wdc, 50, 50) != RED || GetPixel(wdc, 1, 1) == RED) return 30;
    ReleaseDC(win, wdc);
    if (!SetWindowRgn(win, 0, 0) || GetWindowRgn(win, probe) != 0) return 31;
    DestroyWindow(win);
    return PRINT("GUI region shapes OK\n") ? 0 : 32;
}
