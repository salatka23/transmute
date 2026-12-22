// The device-independent core of GDI: every stored pixel layout, raster
// operations on whole pixels, mapping modes and world transforms, dash and
// hatch phases, premultiplied blending, paths of all curve functions and
// the region levels of a device context.
#include "api.h"

typedef struct { u32 size; int width, height; u16 planes, depth; u32 compression, image_size; int xres, yres; u32 used, important; } bitmap_header;
typedef struct { bitmap_header header; u32 colors[4]; } bitmap_info;
typedef struct { int x, y; } point;
typedef struct { int left, top, right, bottom; } rect;
typedef struct { float m11, m12, m21, m22, dx, dy; } xform;

IMPORT handle CreateCompatibleDC(handle);
IMPORT handle CreateDIBSection(handle, const void*, u32, void**, handle, u32);
IMPORT handle SelectObject(handle, handle);
IMPORT int DeleteObject(handle);
IMPORT int DeleteDC(handle);
IMPORT handle GetStockObject(int);
IMPORT u32 GetPixel(handle, int, int);
IMPORT u32 SetPixel(handle, int, int, u32);
IMPORT int PatBlt(handle, int, int, int, int, u32);
IMPORT int BitBlt(handle, int, int, int, int, handle, int, int, u32);
IMPORT int StretchBlt(handle, int, int, int, int, handle, int, int, int, int, u32);
IMPORT int StretchDIBits(handle, int, int, int, int, int, int, int, int, const void*, const void*, u32, u32);
IMPORT int PlgBlt(handle, const point*, handle, int, int, int, int, handle, int, int);
IMPORT int GdiAlphaBlend(handle, int, int, int, int, handle, int, int, int, int, u32);
IMPORT int SetStretchBltMode(handle, int);
IMPORT handle CreatePen(int, int, u32);
IMPORT handle CreateSolidBrush(u32);
IMPORT int MoveToEx(handle, int, int, point*);
IMPORT int LineTo(handle, int, int);
IMPORT int Rectangle(handle, int, int, int, int);
IMPORT int SetBkMode(handle, int);
IMPORT int SetMapMode(handle, int);
IMPORT int SetWindowExtEx(handle, int, int, void*);
IMPORT int SetViewportExtEx(handle, int, int, void*);
IMPORT int SetViewportOrgEx(handle, int, int, void*);
IMPORT int SetGraphicsMode(handle, int);
IMPORT int SetWorldTransform(handle, const xform*);
IMPORT int LPtoDP(handle, point*, int);
IMPORT int DPtoLP(handle, point*, int);
IMPORT int SaveDC(handle);
IMPORT int RestoreDC(handle, int);
IMPORT int BeginPath(handle);
IMPORT int EndPath(handle);
IMPORT int GetPath(handle, point*, u8*, int);
IMPORT int GetCurrentPositionEx(handle, point*);
IMPORT int PolyDraw(handle, const point*, const u8*, int);
IMPORT int AngleArc(handle, int, int, u32, float, float);
IMPORT int SetMiterLimit(handle, float, float*);
IMPORT int GetMiterLimit(handle, float*);
IMPORT int SetMetaRgn(handle);
IMPORT int GetMetaRgn(handle, handle);
IMPORT int IntersectClipRect(handle, int, int, int, int);
IMPORT int SelectClipRgn(handle, handle);
IMPORT int GetClipBox(handle, rect*);
IMPORT handle CreateRectRgn(int, int, int, int);
IMPORT int GetRgnBox(handle, rect*);
IMPORT handle CreateDIBPatternBrushPt(const void*, u32);

enum { RED = 0x0000ff, GREEN = 0x00ff00, BLUE = 0xff0000, WHITE = 0xffffff,
       SRCCOPY = 0xcc0020, SRCAND = 0x8800c6, WHITENESS = 0xff0062, DSTINVERT = 0x550009, PATCOPY = 0xf00021 };

int _fltused = 0;
static handle dc;
static u32 *canvas;
static void clear(void) { PatBlt(dc, 0, 0, 64, 64, WHITENESS); }
static u32 at(int x, int y) { return canvas[y * 64 + x] & 0xffffff; } // 0xRRGGBB

// Draw red, green and blue pixels into a section and return its raw bytes.
static int layout(u16 depth, u32 compression, const u32* table, u8* raw, u32* seen) {
    bitmap_info info = {{40, 4, -1, 1, depth, compression, 0, 0, 0, depth <= 8 ? 4 : 0, 0}, {0}};
    if (table) for (int i = 0; i < 4; ++i) info.colors[i] = table[i];
    void* bits = 0;
    handle memory = CreateCompatibleDC(0), section = CreateDIBSection(memory, &info, 0, &bits, 0, 0);
    if (!section) return 0;
    handle old = SelectObject(memory, section);
    PatBlt(memory, 0, 0, 4, 1, 0x42);
    SetPixel(memory, 0, 0, RED); SetPixel(memory, 1, 0, GREEN); SetPixel(memory, 2, 0, BLUE);
    for (int i = 0; i < 16; ++i) raw[i] = 0;
    for (int i = 0; i < (4 * depth + 7) / 8; ++i) raw[i] = ((u8*)bits)[i];
    for (int i = 0; i < 4; ++i) seen[i] = GetPixel(memory, i, 0);
    // The pixels keep their colours on the way to the 32-bit canvas.
    const int copied = BitBlt(dc, 0, 0, 4, 1, memory, 0, 0, SRCCOPY) && at(0, 0) == 0xff0000 && at(1, 0) == 0x00ff00 &&
                       at(2, 0) == 0x0000ff && !at(3, 0);
    SelectObject(memory, old);
    return DeleteObject(section) && DeleteDC(memory) && copied;
}
static int primaries(const u32* seen) { return seen[0] == RED && seen[1] == GREEN && seen[2] == BLUE && !seen[3]; }

int entry(void) {
    bitmap_header header = {40, 64, -64, 1, 32, 0, 0, 0, 0, 0, 0};
    dc = CreateCompatibleDC(0);
    handle section = CreateDIBSection(0, &header, 0, (void**)&canvas, 0, 0);
    if (!dc || !section || !SelectObject(dc, section)) return 1;
    u8 raw[16];
    u32 seen[4];

    // Stored layouts.
    static const u32 table[4] = {0, 0xff0000, 0x00ff00, 0x0000ff}, r5g6b5[4] = {0xf800, 0x7e0, 0x1f},
                     swapped[4] = {0xff, 0xff00, 0xff0000}, deep[4] = {0x3ff00000, 0xffc00, 0x3ff};
    if (!layout(8, 0, table, raw, seen) || !primaries(seen) || raw[0] != 1 || raw[1] != 2 || raw[2] != 3 || raw[3]) return 2;
    if (!layout(4, 0, table, raw, seen) || !primaries(seen) || raw[0] != 0x12 || raw[1] != 0x30) return 3;
    if (!layout(16, 0, 0, raw, seen) || !primaries(seen) || ((u16*)raw)[0] != 0x7c00 || ((u16*)raw)[1] != 0x3e0 ||
        ((u16*)raw)[2] != 0x1f) return 4;
    if (!layout(16, 3, r5g6b5, raw, seen) || !primaries(seen) || ((u16*)raw)[0] != 0xf800 || ((u16*)raw)[1] != 0x7e0) return 5;
    if (!layout(24, 0, 0, raw, seen) || !primaries(seen) || raw[2] != 0xff || raw[4] != 0xff || raw[6] != 0xff) return 6;
    if (!layout(32, 3, swapped, raw, seen) || !primaries(seen) || ((u32*)raw)[0] != 0xff || ((u32*)raw)[2] != 0xff0000) return 7;
    if (!layout(32, 3, deep, raw, seen) || !primaries(seen) || ((u32*)raw)[0] != 0x3fc00000) return 8;

    // Raster operations act on whole pixels, fourth byte included.
    canvas[0] = 0x12345678;
    if (!PatBlt(dc, 0, 0, 1, 1, DSTINVERT) || canvas[0] != 0xedcba987) return 9;

    // StretchDIBits: source origin at the bottom, mirrored copies, results.
    static const u32 four[4] = {1, 2, 3, 4};
    bitmap_info up = {{40, 2, 2, 1, 32, 0, 0, 0, 0, 0, 0}, {0}}, down = {{40, 2, -2, 1, 32, 0, 0, 0, 0, 0, 0}, {0}};
    clear();
    if (StretchDIBits(dc, 0, 0, 2, 1, 0, 0, 2, 1, four, &up, 0, SRCCOPY) != 1 || at(0, 0) != 1 || at(1, 0) != 2) return 10;
    if (StretchDIBits(dc, 0, 0, 2, 2, 0, 0, 2, 2, four, &down, 0, SRCCOPY) != 2 || at(0, 0) != 1 || at(0, 1) != 3) return 11;
    if (StretchDIBits(dc, 0, 0, 2, 2, 0, 0, 2, 2, four, &down, 0, SRCAND) != -2) return 12;
    if (StretchDIBits(dc, 11, 0, -2, 2, 0, 0, 2, 2, four, &up, 0, SRCCOPY) != 2 || at(11, 0) != 3 || at(10, 0) != 4) return 13;

    // A parallelogram: a quarter turn of a 2x2 square.
    handle memory = CreateCompatibleDC(0);
    u32* tile;
    bitmap_header small = {40, 2, -2, 1, 32, 0, 0, 0, 0, 0, 0};
    handle square = CreateDIBSection(0, &small, 0, (void**)&tile, 0, 0), unused = SelectObject(memory, square);
    tile[0] = 0xff0000; tile[1] = 0x00ff00; tile[2] = 0x0000ff; tile[3] = 0;
    static const point turn[3] = {{22, 20}, {22, 22}, {20, 20}};
    if (!PlgBlt(dc, turn, memory, 0, 0, 2, 2, 0, 0, 0) || at(21, 20) != 0xff0000 || at(21, 21) != 0x00ff00 ||
        at(20, 20) != 0x0000ff || at(20, 21)) return 14;

    // Premultiplied blending rounds the scaled source on its own.
    tile[0] = 0x80800000;
    canvas[0] = 0xff0000ff;
    if (!GdiAlphaBlend(dc, 0, 0, 1, 1, memory, 0, 0, 1, 1, 0x01800000) || canvas[0] != 0xff4000bf) return 15;
    if (!GdiAlphaBlend(dc, 0, 0, 1, 1, memory, 0, 0, 1, 1, 0x00ff0000) || canvas[0] != 0x80800000) return 16;

    // Dashes are 18 pixels with gaps of 6, dots and their gaps are 3.
    clear();
    SetBkMode(dc, 1);
    handle dash = CreatePen(1, 1, RED), dot = CreatePen(2, 1, RED), old_pen = SelectObject(dc, dash);
    MoveToEx(dc, 0, 5, 0); LineTo(dc, 60, 5);
    if (at(17, 5) != 0xff0000 || at(18, 5) != 0xffffff || at(23, 5) != 0xffffff || at(24, 5) != 0xff0000) return 17;
    SelectObject(dc, dot);
    MoveToEx(dc, 0, 7, 0); LineTo(dc, 60, 7);
    if (at(2, 7) != 0xff0000 || at(3, 7) != 0xffffff || at(6, 7) != 0xff0000) return 18;
    // A dashed rectangle starts at its top right corner and runs left.
    SelectObject(dc, dash);
    Rectangle(dc, 10, 10, 50, 40);
    if (at(49, 10) != 0xff0000 || at(32, 10) != 0xff0000 || at(31, 10) != 0xffffff || at(25, 10) != 0xff0000) return 19;
    SelectObject(dc, old_pen);

    // Mapping modes scale widths and boxes.
    clear();
    const int saved = SaveDC(dc);
    handle red = CreateSolidBrush(RED), wide = CreatePen(0, 2, BLUE), old_brush = SelectObject(dc, red);
    SetMapMode(dc, 8);
    SetWindowExtEx(dc, 10, 10, 0); SetViewportExtEx(dc, 20, -20, 0); SetViewportOrgEx(dc, 4, 44, 0);
    point p = {3, 5};
    if (!LPtoDP(dc, &p, 1) || p.x != 10 || p.y != 34 || !DPtoLP(dc, &p, 1) || p.x != 3 || p.y != 5) return 20;
    if (!PatBlt(dc, 1, 2, 3, 4, PATCOPY) || at(6, 39) != 0xff0000 || at(11, 32) != 0xff0000 || at(12, 34) != 0xffffff ||
        at(8, 41) != 0xffffff || at(8, 31) != 0xffffff) return 21;
    SelectObject(dc, wide);
    MoveToEx(dc, 10, 10, 0); LineTo(dc, 20, 10);
    if (at(34, 23) != 0x0000ff || at(34, 25) != 0x0000ff || at(34, 20) != 0xffffff || at(34, 28) != 0xffffff) return 22;
    if (!RestoreDC(dc, saved)) return 23;

    // A world transform turns boxes, pictures and patterns.
    clear();
    static const xform quarter = {0, 1, -1, 0, 40, 10};
    SaveDC(dc);
    if (SetWorldTransform(dc, &quarter) || !SetGraphicsMode(dc, 2) || !SetWorldTransform(dc, &quarter)) return 24;
    SelectObject(dc, red);
    if (!PatBlt(dc, 0, 0, 20, 5, PATCOPY) || at(36, 11) != 0xff0000 || at(36, 28) != 0xff0000 || at(33, 20) != 0xffffff ||
        at(42, 20) != 0xffffff) return 25;
    tile[0] = 0xff0000; tile[1] = 0x00ff00; tile[2] = 0x0000ff; tile[3] = 0;
    if (!StretchBlt(dc, 30, 0, 8, 8, memory, 0, 0, 2, 2, SRCCOPY) || at(38, 41) != 0xff0000 || at(38, 46) != 0x00ff00 ||
        at(33, 41) != 0x0000ff || at(33, 46)) return 26;
    RestoreDC(dc, -1);

    // Every curve ends up in an open path, and nothing is drawn meanwhile.
    clear();
    static const point draw[6] = {{10, 10}, {20, 10}, {20, 20}, {25, 25}, {30, 25}, {35, 20}};
    static const u8 kinds[6] = {6, 2, 3, 4, 4, 4}, broken[2] = {2, 4};
    point points[64];
    u8 types[64];
    if (!BeginPath(dc) || !PolyDraw(dc, draw, kinds, 6) || PolyDraw(dc, draw, broken, 2)) return 27;
    if (!GetCurrentPositionEx(dc, &p) || p.x != 35 || p.y != 20) return 28;
    if (!AngleArc(dc, 30, 30, 10, 0, 90) || !GetCurrentPositionEx(dc, &p) || p.x != 30 || p.y != 20 || !EndPath(dc)) return 29;
    const int count = GetPath(dc, points, types, 64);
    if (count < 10 || types[0] != 6 || types[2] != 3 || points[count - 1].x != 30 || points[count - 1].y != 20 ||
        types[count - 1] != 4 || at(15, 10) != 0xffffff) return 30;
    float limit = 0, before = 0;
    if (!GetMiterLimit(dc, &limit) || limit != 10 || !SetMiterLimit(dc, 4, &before) || before != 10 || SetMiterLimit(dc, .5f, 0)) return 31;

    // SetMetaRgn moves the clip region below later selections.
    rect box;
    handle region = CreateRectRgn(0, 0, 0, 0);
    if (GetMetaRgn(dc, region) || IntersectClipRect(dc, 10, 10, 40, 40) != 2 || SetMetaRgn(dc) != 2 ||
        GetMetaRgn(dc, region) != 1 || GetRgnBox(region, &box) != 2 || box.left != 10 || box.bottom != 40) return 32;
    if (SelectClipRgn(dc, 0) != 2 || GetClipBox(dc, &box) != 2 || box.left != 10 || box.right != 40) return 33;
    if (!PatBlt(dc, 0, 0, 64, 64, 0x42) || at(9, 20) != 0xffffff || at(10, 20) || at(40, 20) != 0xffffff) return 34;

    SelectObject(dc, old_brush);
    SelectObject(memory, unused);
    if (!DeleteObject(red) || !DeleteObject(wide) || !DeleteObject(dash) || !DeleteObject(dot) || !DeleteObject(region) ||
        !DeleteObject(square) || !DeleteDC(memory) || !DeleteDC(dc) || !DeleteObject(section)) return 35;
    return PRINT("GUI drawing core OK\n") ? 0 : 36;
}
