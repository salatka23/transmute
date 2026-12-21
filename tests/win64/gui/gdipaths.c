// GDI paths (BeginPath through SelectClipPath, PolyDraw) and the text
// information queries that applications make after selecting a font.
#include "api.h"

typedef struct { u32 size; int width, height; u16 planes, depth; u32 compression, image_size; int xres, yres; u32 used, important; } bitmap_header;
typedef struct { int x, y; } point;
typedef struct { u32 style; u32 color; u64 hatch; } log_brush;
typedef struct { u32 usb[4]; u32 csb[2]; } font_signature;

IMPORT handle CreateCompatibleDC(handle);
IMPORT int DeleteDC(handle);
IMPORT handle CreateDIBSection(handle, const void*, u32, void**, handle, u32);
IMPORT handle SelectObject(handle, handle);
IMPORT int DeleteObject(handle);
IMPORT handle GetStockObject(int);
IMPORT u32 GetPixel(handle, int, int);
IMPORT int PatBlt(handle, int, int, int, int, u32);
IMPORT int MoveToEx(handle, int, int, point*);
IMPORT int LineTo(handle, int, int);
IMPORT int Rectangle(handle, int, int, int, int);
IMPORT int Ellipse(handle, int, int, int, int);
IMPORT handle CreateSolidBrush(u32);
IMPORT int BeginPath(handle);
IMPORT int EndPath(handle);
IMPORT int AbortPath(handle);
IMPORT int CloseFigure(handle);
IMPORT int StrokePath(handle);
IMPORT int FillPath(handle);
IMPORT int StrokeAndFillPath(handle);
IMPORT handle PathToRegion(handle);
IMPORT int GetPath(handle, point*, u8*, int);
IMPORT int FlattenPath(handle);
IMPORT int WidenPath(handle);
IMPORT int SelectClipPath(handle, int);
IMPORT int PolyDraw(handle, const point*, const u8*, int);
IMPORT int PtInRegion(handle, int, int);
IMPORT int SelectClipRgn(handle, handle);
IMPORT handle ExtCreatePen(u32, u32, const log_brush*, u32, const u32*);
IMPORT int GetTextCharsetInfo(handle, font_signature*, u32);
IMPORT int GetTextCharset(handle);
IMPORT u32 GetFontUnicodeRanges(handle, void*);
IMPORT u32 GetGlyphIndicesW(handle, const u16*, int, u16*, u32);
IMPORT u32 GetFontLanguageInfo(handle);

#define WHITENESS 0x00ff0062
#define BLACKNESS 0x00000042
#define RED 0x0000ff
#define PT_CLOSEFIGURE 1
#define PT_LINETO 2
#define PT_BEZIERTO 4
#define PT_MOVETO 6

static handle dc;
static point points[512];
static u8 types[512];

int entry(void) {
    bitmap_header header = {sizeof(header), 120, -120, 1, 32, 0, 0, 0, 0, 0, 0};
    void* bits;
    dc = CreateCompatibleDC(0);
    handle canvas = CreateDIBSection(0, &header, 0, &bits, 0, 0);
    if (!dc || !canvas) return 1;
    SelectObject(dc, canvas);
    PatBlt(dc, 0, 0, 120, 120, WHITENESS);

    // A closed triangle: three points with the close flag on the last.
    if (!BeginPath(dc) || !MoveToEx(dc, 10, 10, 0) || !LineTo(dc, 60, 10) || !LineTo(dc, 60, 60) ||
        !CloseFigure(dc) || !EndPath(dc)) return 2;
    if (GetPath(dc, 0, 0, 0) != 3) return 3;
    if (GetPath(dc, points, types, 3) != 3 || types[0] != PT_MOVETO || types[1] != PT_LINETO ||
        types[2] != (PT_LINETO | PT_CLOSEFIGURE) || points[1].x != 60 || points[2].y != 60) return 4;
    handle red = CreateSolidBrush(RED);
    handle old_brush = SelectObject(dc, red);
    SelectObject(dc, GetStockObject(8)); // NULL_PEN
    if (!FillPath(dc)) return 5;
    if (GetPixel(dc, 50, 20) != RED || GetPixel(dc, 20, 50) != 0xffffff) return 6;
    // Filling consumes the path.
    SetLastError(0);
    if (GetPath(dc, 0, 0, 0) != -1 || GetLastError() != 1003) return 7;
    if (StrokePath(dc) || FillPath(dc)) return 8;

    // Drawing calls outside a bracket still draw.
    if (!BeginPath(dc) || !Rectangle(dc, 70, 70, 110, 110) || !EndPath(dc)) return 9;
    if (GetPixel(dc, 90, 90) != 0xffffff) return 10;
    handle region = PathToRegion(dc);
    if (!region || !PtInRegion(region, 90, 90) || PtInRegion(region, 50, 50)) return 11;
    DeleteObject(region);
    if (PathToRegion(dc)) return 12;

    // AbortPath discards an open bracket.
    BeginPath(dc);
    LineTo(dc, 100, 100);
    if (!AbortPath(dc) || GetPath(dc, 0, 0, 0) != -1) return 13;

    // Flattening turns the ellipse's Bezier curves into lines.
    BeginPath(dc);
    Ellipse(dc, 10, 70, 60, 110);
    EndPath(dc);
    int curved = GetPath(dc, points, types, 512), bezier = 0;
    for (int i = 0; i < curved; ++i) bezier |= (types[i] & ~PT_CLOSEFIGURE) == PT_BEZIERTO;
    if (curved <= 0 || !bezier) return 14;
    if (!FlattenPath(dc)) return 15;
    int flat = GetPath(dc, points, types, 512);
    if (flat <= curved / 3) return 16;
    for (int i = 0; i < flat; ++i) if ((types[i] & ~PT_CLOSEFIGURE) == PT_BEZIERTO) return 17;
    AbortPath(dc);

    // Stroke with a black pen, then widen a line into an outline.
    PatBlt(dc, 0, 0, 120, 120, WHITENESS);
    SelectObject(dc, GetStockObject(7)); // BLACK_PEN
    BeginPath(dc);
    MoveToEx(dc, 5, 100, 0);
    LineTo(dc, 115, 100);
    EndPath(dc);
    if (!StrokePath(dc) || GetPixel(dc, 60, 100) != 0 || GetPixel(dc, 60, 90) != 0xffffff) return 18;
    log_brush solid = {0, 0, 0};
    handle wide = ExtCreatePen(0x10000, 10, &solid, 0, 0); // PS_GEOMETRIC
    handle old_pen = SelectObject(dc, wide);
    BeginPath(dc);
    MoveToEx(dc, 10, 30, 0);
    LineTo(dc, 110, 30);
    EndPath(dc);
    if (!WidenPath(dc) || GetPath(dc, 0, 0, 0) < 4) return 19;
    SelectObject(dc, red);
    SelectObject(dc, GetStockObject(8));
    if (!FillPath(dc) || GetPixel(dc, 60, 33) != RED || GetPixel(dc, 60, 40) != 0xffffff) return 20;
    SelectObject(dc, old_pen);
    DeleteObject(wide);

    // The path becomes the clip region.
    PatBlt(dc, 0, 0, 120, 120, WHITENESS);
    BeginPath(dc);
    Rectangle(dc, 0, 0, 20, 20);
    EndPath(dc);
    if (!SelectClipPath(dc, 5)) return 21; // RGN_COPY
    PatBlt(dc, 0, 0, 120, 120, BLACKNESS);
    // GetPixel reports CLR_INVALID outside the clip region.
    if (GetPixel(dc, 10, 10) != 0 || GetPixel(dc, 40, 40) != 0xffffffff) return 22;
    SelectClipRgn(dc, 0);
    if (GetPixel(dc, 40, 40) != 0xffffff) return 122;

    // PolyDraw outside a bracket draws its figures.
    static const point poly[] = {{10, 60}, {100, 60}, {100, 80}};
    static const u8 kinds[] = {PT_MOVETO, PT_LINETO, PT_LINETO};
    PatBlt(dc, 0, 0, 120, 120, WHITENESS);
    if (!PolyDraw(dc, poly, kinds, 3) || GetPixel(dc, 50, 60) != 0 || GetPixel(dc, 100, 70) != 0) return 23;

    // Text information for the default font.
    font_signature signature = {{0}, {0}};
    if (GetTextCharsetInfo(dc, &signature, 0) != 0 || GetTextCharset(dc) != 0 || !(signature.csb[0] & 1) ||
        !signature.usb[0]) return 24;
    u32 bytes = GetFontUnicodeRanges(dc, 0);
    if (bytes < 16) return 25;
    static const u16 chars[] = {'A', 0xe000};
    u16 glyphs[2] = {0, 0};
    if (GetGlyphIndicesW(dc, chars, 2, glyphs, 1) != 2 || !glyphs[0] || glyphs[0] == 0xffff || glyphs[1] != 0xffff)
        return 26;
    if (GetFontLanguageInfo(dc) == 0xffffffff) return 27;

    SelectObject(dc, old_brush);
    DeleteObject(red);
    if (!DeleteDC(dc) || !DeleteObject(canvas)) return 28;
    return PRINT("GUI paths and text info OK\n") ? 0 : 29;
}
