// Hatched, bitmap and DIB pattern brushes tile from the DC brush origin.
// Monochrome patterns and hatch gaps take the DC text and background
// colours; DrawFocusRect is an XOR frame that a second call removes.
#include "api.h"

typedef struct { int left, top, right, bottom; } rect;
typedef struct { int x, y; } point;
typedef struct { u32 size; int width, height; u16 planes, depth; u32 compression, image_size; int xres, yres; u32 used, important; } bitmap_header;
typedef struct { u32 style, color; u64 hatch; } log_brush;

IMPORT handle CreateCompatibleDC(handle);
IMPORT int DeleteDC(handle);
IMPORT handle CreateDIBSection(handle, const bitmap_header*, u32, void**, handle, u32);
IMPORT handle CreateBitmap(int, int, u32, u32, const void*);
IMPORT handle SelectObject(handle, handle);
IMPORT int DeleteObject(handle);
IMPORT handle GetStockObject(int);
IMPORT u32 GetPixel(handle, int, int);
IMPORT u32 SetTextColor(handle, u32);
IMPORT u32 SetBkColor(handle, u32);
IMPORT int SetBkMode(handle, int);
IMPORT int PatBlt(handle, int, int, int, int, u32);
IMPORT int Rectangle(handle, int, int, int, int);
IMPORT int GetObjectW(handle, int, void*);
IMPORT handle CreateSolidBrush(u32);
IMPORT handle CreateHatchBrush(int, u32);
IMPORT handle CreatePatternBrush(handle);
IMPORT handle CreateDIBPatternBrushPt(const void*, u32);
IMPORT handle CreateBrushIndirect(const log_brush*);
IMPORT int SetBrushOrgEx(handle, int, int, point*);
IMPORT int GetBrushOrgEx(handle, point*);
IMPORT int UnrealizeObject(handle);
IMPORT u32 GetObjectType(handle);
IMPORT int FillRect(handle, const rect*, handle);
IMPORT int DrawFocusRect(handle, const rect*);

enum { RED = 0x0000ff, GREEN = 0x00ff00, BLUE = 0xff0000, WHITE = 0xffffff, YELLOW = 0x00ffff };
enum { HS_CROSS = 4, HS_FDIAGONAL = 2, TRANSPARENT = 1, OPAQUE = 2, PATCOPY = 0xf00021 };

static const rect all = {0, 0, 16, 16};
static const u16 mono_rows[8] = {0x0f, 0x0f, 0x0f, 0x0f, 0xff, 0xff, 0xff, 0xff};
// A packed 8-bit DIB: 2x2, bottom-up, two palette entries (RGBQUAD).
static const struct { bitmap_header h; u32 colors[2]; u8 bits[8]; } packed = {
    {40, 2, 2, 1, 8, 0, 0, 0, 0, 2, 0}, {0x00ff0000, 0x0000ff00}, {1, 0, 0, 0, 0, 1, 0, 0}};

static handle fill(handle dc, handle brush) { return FillRect(dc, &all, brush) ? dc : 0; }

int entry(void) {
    bitmap_header header = {40, 16, -16, 1, 32, 0, 0, 0, 0, 0, 0};
    void* bits = 0;
    handle dc = CreateCompatibleDC(0);
    handle section = CreateDIBSection(dc, &header, 0, &bits, 0, 0);
    if (!dc || !section) return 1;
    handle old_bitmap = SelectObject(dc, section);
    handle white = CreateSolidBrush(WHITE), blue = CreateSolidBrush(BLUE);

    // The lines of a tile are its row 3 and its column 4. Hatch lines use the brush colour; gaps use the background colour.
    handle cross = CreateHatchBrush(HS_CROSS, RED);
    if (!cross || CreateHatchBrush(12, RED)) return 2;
    if (!fill(dc, cross) || GetPixel(dc, 0, 3) != RED || GetPixel(dc, 12, 8) != RED || GetPixel(dc, 1, 1) != WHITE) return 3;
    SetBkColor(dc, GREEN);
    if (!fill(dc, cross) || GetPixel(dc, 1, 1) != GREEN || GetPixel(dc, 4, 8) != RED) return 4;
    if (!fill(dc, blue) || !SetBkMode(dc, TRANSPARENT) || !fill(dc, cross)) return 5;
    if (GetPixel(dc, 1, 1) != BLUE || GetPixel(dc, 4, 5) != RED) return 6;
    SetBkMode(dc, OPAQUE);

    // The brush origin shifts the tile in device pixels.
    point origin = {7, 7};
    if (!SetBrushOrgEx(dc, 1, 1, &origin) || origin.x || origin.y) return 7;
    if (!GetBrushOrgEx(dc, &origin) || origin.x != 1 || origin.y != 1) return 8;
    if (!fill(dc, cross) || GetPixel(dc, 5, 1) != RED || GetPixel(dc, 4, 1) != GREEN) return 9;
    if (!SetBrushOrgEx(dc, 0, 0, 0)) return 10;

    // A selected hatch brush fills shapes and pattern blits.
    handle diagonal = CreateHatchBrush(HS_FDIAGONAL, BLUE);
    handle old_brush = SelectObject(dc, diagonal);
    if (!fill(dc, white) || !PatBlt(dc, 0, 0, 16, 16, PATCOPY)) return 11;
    if (GetPixel(dc, 3, 3) != BLUE || GetPixel(dc, 11, 3) != BLUE || GetPixel(dc, 4, 3) != GREEN) return 12;
    if (!fill(dc, white) || !Rectangle(dc, 2, 2, 14, 14)) return 13;
    if (GetPixel(dc, 9, 9) != BLUE || GetPixel(dc, 9, 10) != GREEN || GetPixel(dc, 0, 0) != WHITE) return 14;
    SelectObject(dc, old_brush);

    // Monochrome bitmaps: 0 bits take the text colour, 1 bits the background.
    handle mono = CreateBitmap(8, 8, 1, 1, mono_rows);
    handle pattern = CreatePatternBrush(mono);
    if (!mono || !pattern) return 15;
    SetTextColor(dc, BLUE);
    SetBkColor(dc, YELLOW);
    if (!fill(dc, pattern) || GetPixel(dc, 0, 0) != BLUE || GetPixel(dc, 5, 0) != YELLOW ||
        GetPixel(dc, 0, 6) != YELLOW || GetPixel(dc, 8, 0) != BLUE) return 16;
    SetTextColor(dc, RED);
    if (!fill(dc, pattern) || GetPixel(dc, 13, 9) != YELLOW || GetPixel(dc, 9, 9) != RED) return 17;
    if (CreatePatternBrush((handle)0x1234) || GetLastError() != 87) return 18;

    // DIB pattern brushes carry their own colour table.
    handle dib = CreateDIBPatternBrushPt(&packed, 0);
    if (!dib || !fill(dc, dib)) return 19;
    if (GetPixel(dc, 0, 1) != GREEN || GetPixel(dc, 1, 1) != RED || GetPixel(dc, 0, 0) != RED ||
        GetPixel(dc, 1, 0) != GREEN || GetPixel(dc, 2, 3) != GREEN) return 20;

    // CreateBrushIndirect and GetObject agree on LOGBRUSH.
    log_brush lb = {2, RED, HS_CROSS}, back = {0, 0, 0};
    handle indirect = CreateBrushIndirect(&lb);
    if (!indirect || GetObjectW(indirect, sizeof(back), &back) != sizeof(back) ||
        back.style != 2 || back.color != RED || back.hatch != HS_CROSS) return 21;
    lb.style = 1;
    if (CreateBrushIndirect(&lb) != GetStockObject(5)) return 22;
    lb.style = 3; lb.hatch = (u64)mono;
    handle indirect_pattern = CreateBrushIndirect(&lb);
    if (!indirect_pattern || GetObjectW(indirect_pattern, sizeof(back), &back) != sizeof(back) ||
        back.style != 3 || back.hatch != (u64)mono) return 23;

    // Object types.
    if (GetObjectType(dc) != 10 || GetObjectType(cross) != 2 || GetObjectType(section) != 7 ||
        GetObjectType(GetStockObject(7)) != 1 || GetObjectType(GetStockObject(17)) != 6) return 24;
    if (GetObjectType((handle)0x1234) || !UnrealizeObject(pattern)) return 25;

    // DrawFocusRect inverts alternate frame pixels; twice restores them.
    rect focus = {2, 2, 10, 10};
    if (!fill(dc, white) || !DrawFocusRect(dc, &focus)) return 26;
    if (GetPixel(dc, 2, 2) != 0 || GetPixel(dc, 3, 2) != WHITE || GetPixel(dc, 9, 5) != 0 ||
        GetPixel(dc, 5, 5) != WHITE) return 27;
    if (!DrawFocusRect(dc, &focus) || GetPixel(dc, 2, 2) != WHITE || GetPixel(dc, 9, 5) != WHITE) return 28;

    // The DIB section memory reflects the patterned fills.
    if (!fill(dc, cross) || ((u32*)bits)[4] != 0xff0000u) return 29; // RED as BGRA
    SelectObject(dc, old_bitmap);
    if (!DeleteObject(cross) || !DeleteObject(diagonal) || !DeleteObject(pattern) || !DeleteObject(dib) ||
        !DeleteObject(indirect) || !DeleteObject(indirect_pattern) || !DeleteObject(mono) ||
        !DeleteObject(white) || !DeleteObject(blue) || !DeleteObject(section) || !DeleteDC(dc)) return 30;
    if (GetObjectType(cross)) return 31;
    return PRINT("GUI pattern brushes OK\n") ? 0 : 32;
}
