// GDI geometry beyond lines and boxes: extended and indirect pens, elliptic
// arcs, chords and pies in both arc directions, Bezier curves, multi-contour
// polygons under both fill modes, flood fills, partial-scan DIB transfers
// and the display gamma ramp.
#include "api.h"

typedef struct { u32 size; int width, height; u16 planes, depth; u32 compression, image_size; int xres, yres; u32 used, important; } bitmap_header;
typedef struct { bitmap_header header; u32 colors[4]; } bitmap_info4;
typedef struct { u32 style; u32 color; u64 hatch; } log_brush;
typedef struct { u32 style; int width, unused; u32 color; } log_pen;
typedef struct { int x, y; } point;

IMPORT handle CreateCompatibleDC(handle);
IMPORT int DeleteDC(handle);
IMPORT handle CreateDIBSection(handle, const void*, u32, void**, handle, u32);
IMPORT handle SelectObject(handle, handle);
IMPORT int DeleteObject(handle);
IMPORT handle GetStockObject(int);
IMPORT u32 GetPixel(handle, int, int);
IMPORT int PatBlt(handle, int, int, int, int, u32);
IMPORT handle ExtCreatePen(u32, u32, const log_brush*, u32, const u32*);
IMPORT handle CreatePenIndirect(const log_pen*);
IMPORT u32 GetObjectType(handle);
IMPORT int GetObjectW(handle, int, void*);
IMPORT int MoveToEx(handle, int, int, point*);
IMPORT int LineTo(handle, int, int);
IMPORT int GetCurrentPositionEx(handle, point*);
IMPORT int Arc(handle, int, int, int, int, int, int, int, int);
IMPORT int ArcTo(handle, int, int, int, int, int, int, int, int);
IMPORT int Chord(handle, int, int, int, int, int, int, int, int);
IMPORT int Pie(handle, int, int, int, int, int, int, int, int);
IMPORT int PolyBezier(handle, const point*, u32);
IMPORT int PolyBezierTo(handle, const point*, u32);
IMPORT int PolyPolygon(handle, const point*, const int*, int);
IMPORT int PolyPolyline(handle, const point*, const u32*, u32);
IMPORT int SetPolyFillMode(handle, int);
IMPORT int SetArcDirection(handle, int);
IMPORT int GetArcDirection(handle);
IMPORT int ExtFloodFill(handle, int, int, u32, u32);
IMPORT int FloodFill(handle, int, int, u32);
IMPORT int Rectangle(handle, int, int, int, int);
IMPORT int SetDIBitsToDevice(handle, int, int, u32, u32, int, int, u32, u32, const void*, const void*, u32);
IMPORT int GetDeviceGammaRamp(handle, u16*);
IMPORT int SetDeviceGammaRamp(handle, const u16*);
IMPORT handle CreateSolidBrush(u32);

#define WHITENESS 0x00ff0062
#define BLACK_PEN 7
#define NULL_PEN 8
#define NULL_BRUSH 5
#define GRAY 0x808080

static handle dc;
static void clear(void) { PatBlt(dc, 0, 0, 120, 120, WHITENESS); }

int entry(void) {
    bitmap_header header = {sizeof(header), 120, -120, 1, 32, 0, 0, 0, 0, 0, 0};
    void *bits;
    dc = CreateCompatibleDC(0);
    handle canvas = CreateDIBSection(0, &header, 0, &bits, 0, 0);
    if (!dc || !canvas || !SelectObject(dc, canvas)) return 1;
    handle gray = CreateSolidBrush(GRAY);

    // Extended pens describe themselves with EXTLOGPEN.
    log_brush red = {0, 0x0000ff, 0};
    handle wide = ExtCreatePen(0x10000 | 0x200 | 0x2000, 3, &red, 0, 0); // geometric, flat cap, bevel join
    u32 ext[9];
    if (!wide || GetObjectType(wide) != 11 || GetObjectW(wide, sizeof(ext), ext) != 32 ||
        ext[0] != (0x10000 | 0x200 | 0x2000) || ext[1] != 3 || ext[3] != 0x0000ff) return 2;
    if (ExtCreatePen(0, 2, &red, 0, 0)) return 3; // cosmetic pens are one pixel wide
    static const u32 dashes[2] = {4, 2};
    handle user = ExtCreatePen(0x10000 | 7, 1, &red, 2, dashes);
    if (!user || GetObjectW(user, 0, 0) != 36 || GetObjectW(user, sizeof(ext), ext) != 36 || ext[6] != 2 || ext[7] != 4) return 4;
    if (ExtCreatePen(7, 1, &red, 0, 0)) return 5;
    clear();
    handle old_pen = SelectObject(dc, wide);
    MoveToEx(dc, 10, 10, 0);
    LineTo(dc, 50, 10);
    if (GetPixel(dc, 30, 10) != 0x0000ff || GetPixel(dc, 30, 11) != 0x0000ff || GetPixel(dc, 30, 14) != 0xffffff) return 6;
    log_pen plain = {0, 1, 0, 0xff0000};
    handle indirect = CreatePenIndirect(&plain);
    log_pen back;
    if (!indirect || GetObjectType(indirect) != 1 || GetObjectW(indirect, sizeof(back), &back) != sizeof(back) ||
        back.width != 1 || back.color != 0xff0000) return 7;
    SelectObject(dc, GetStockObject(BLACK_PEN));

    // Arcs run counterclockwise by default and clockwise on request.
    clear();
    if (GetArcDirection(dc) != 1 || !Arc(dc, 10, 10, 51, 51, 51, 30, 10, 30)) return 8;
    if (GetPixel(dc, 30, 10) != 0 || GetPixel(dc, 30, 50) != 0xffffff) return 9;
    if (SetArcDirection(dc, 2) != 1 || GetArcDirection(dc) != 2 || SetArcDirection(dc, 3)) return 10;
    clear();
    Arc(dc, 10, 10, 51, 51, 51, 30, 10, 30);
    if (GetPixel(dc, 30, 50) != 0 || GetPixel(dc, 30, 10) != 0xffffff) return 11;
    SetArcDirection(dc, 1);

    // Pies and chords fill with the brush; ArcTo moves the current position.
    clear();
    handle old_brush = SelectObject(dc, gray);
    if (!Pie(dc, 60, 10, 101, 51, 101, 30, 80, 10)) return 12; // upper-right quarter
    if (GetPixel(dc, 90, 20) != GRAY || GetPixel(dc, 70, 40) != 0xffffff || GetPixel(dc, 70, 20) != 0xffffff) return 13;
    if (!Chord(dc, 10, 60, 51, 101, 51, 80, 10, 80)) return 14; // upper half closed by its chord
    if (GetPixel(dc, 30, 70) != GRAY || GetPixel(dc, 30, 90) != 0xffffff) return 15;
    MoveToEx(dc, 0, 0, 0);
    point at;
    if (!ArcTo(dc, 60, 60, 101, 101, 101, 80, 60, 80) || !GetCurrentPositionEx(dc, &at) || at.x != 60 || at.y != 80) return 16;

    // Bezier curves pass through their end points.
    clear();
    static const point straight[4] = {{0, 60}, {10, 60}, {20, 60}, {30, 60}};
    if (!PolyBezier(dc, straight, 4) || GetPixel(dc, 15, 60) != 0 || PolyBezier(dc, straight, 3)) return 17;
    static const point bend[3] = {{10, 50}, {20, 90}, {30, 70}};
    MoveToEx(dc, 0, 70, 0);
    if (!PolyBezierTo(dc, bend, 3) || !GetCurrentPositionEx(dc, &at) || at.x != 30 || at.y != 70) return 18;

    // Two nested squares: alternate fill leaves a hole, winding fills it.
    clear();
    SelectObject(dc, GetStockObject(NULL_PEN));
    static const point squares[8] = {{10, 10}, {60, 10}, {60, 60}, {10, 60}, {20, 20}, {50, 20}, {50, 50}, {20, 50}};
    static const int corners[2] = {4, 4};
    if (!PolyPolygon(dc, squares, corners, 2) || GetPixel(dc, 15, 15) != GRAY || GetPixel(dc, 35, 35) != 0xffffff) return 19;
    SetPolyFillMode(dc, 2);
    if (!PolyPolygon(dc, squares, corners, 2) || GetPixel(dc, 35, 35) != GRAY) return 20;
    SelectObject(dc, GetStockObject(BLACK_PEN));
    static const u32 lines[2] = {2, 2};
    static const point pairs[4] = {{70, 10}, {110, 10}, {70, 20}, {110, 20}};
    if (!PolyPolyline(dc, pairs, lines, 2) || GetPixel(dc, 90, 10) != 0 || GetPixel(dc, 90, 20) != 0 || GetPixel(dc, 90, 15) != 0xffffff) return 21;

    // Flood fills stop at a border colour or replace one surface colour.
    clear();
    SelectObject(dc, GetStockObject(NULL_BRUSH));
    Rectangle(dc, 60, 60, 90, 90);
    SelectObject(dc, gray);
    if (!ExtFloodFill(dc, 75, 75, 0, 0) || GetPixel(dc, 75, 75) != GRAY || GetPixel(dc, 95, 95) != 0xffffff ||
        GetPixel(dc, 60, 75) != 0) return 22;
    if (ExtFloodFill(dc, 60, 75, 0, 0)) return 23; // starting on the border fills nothing
    SelectObject(dc, GetStockObject(0)); // WHITE_BRUSH
    if (!ExtFloodFill(dc, 75, 75, GRAY, 1) || GetPixel(dc, 75, 75) != 0xffffff) return 24;
    if (ExtFloodFill(dc, 75, 75, GRAY, 1) || ExtFloodFill(dc, 75, 75, 0, 2)) return 25;
    SelectObject(dc, gray);
    if (!FloodFill(dc, 100, 100, 0) || GetPixel(dc, 100, 100) != GRAY || GetPixel(dc, 75, 75) != 0xffffff) return 26;

    // SetDIBitsToDevice with only the bottom two scans of a bottom-up DIB.
    clear();
    bitmap_info4 info = {{sizeof(bitmap_header), 4, 4, 1, 8, 0, 0, 0, 0, 4, 0},
                         {0x000000, 0xff0000, 0x00ff00, 0x0000ff}}; // black, red, green, blue
    static const u8 scans[8] = {1, 1, 1, 1, 3, 3, 3, 3}; // bottom row red, the next blue
    if (SetDIBitsToDevice(dc, 10, 10, 4, 4, 0, 0, 0, 2, scans, &info, 0) != 2) return 27;
    if (GetPixel(dc, 10, 13) != 0x0000ff || GetPixel(dc, 13, 12) != 0xff0000 || GetPixel(dc, 10, 11) != 0xffffff ||
        GetPixel(dc, 10, 10) != 0xffffff) return 28;

    // The virtual display keeps the identity gamma ramp.
    static u16 ramp[768];
    if (!GetDeviceGammaRamp(dc, ramp) || ramp[0] != 0 || ramp[255] != 0xffff || ramp[256 + 128] != 128 * 257) return 29;
    if (!SetDeviceGammaRamp(dc, ramp)) return 30;
    for (int i = 0; i < 768; ++i) ramp[i] /= 2;
    if (SetDeviceGammaRamp(dc, ramp)) return 31;

    SelectObject(dc, old_pen);
    SelectObject(dc, old_brush);
    if (!DeleteObject(wide) || !DeleteObject(user) || !DeleteObject(indirect) || !DeleteObject(gray)) return 32;
    if (GetObjectType(wide)) return 33;
    if (!DeleteDC(dc) || !DeleteObject(canvas)) return 34;
    return PRINT("GUI curves OK\n") ? 0 : 35;
}
