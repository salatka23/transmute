// GDI+ flat API: startup, bitmaps over owned and caller memory, drawing
// into images and GDI DCs, LockBits conversion, matrices, paths, regions,
// text measurement and a PNG round trip through the built-in codecs.
#include "api.h"

int _fltused;

typedef struct { u32 version; void* callback; int no_thread, no_codecs; } startup_input;
typedef struct { void* hook; void* unhook; } startup_output;
typedef struct { float x, y, w, h; } rectf;
typedef struct { int x, y, w, h; } recti;
typedef struct { float x, y; } pointf;
typedef struct { u32 width, height; int stride; u32 format; void* scan; u64 reserved; } bitmap_data;
typedef struct { u32 a; u16 b, c; u8 d[8]; } guid;
typedef struct {
    guid clsid, format;
    const u16 *name, *dll, *description, *extensions, *mime;
    u32 flags, version, signatures, signature_size;
    const u8 *pattern, *mask;
} codec_info;
typedef struct { u32 size; int width, height; u16 planes, depth; u32 compression, image_size; int xres, yres; u32 used, important; } bitmap_header;
_Static_assert(sizeof(startup_input) == 24 && sizeof(bitmap_data) == 32 && sizeof(codec_info) == 104, "GDI+ records");

IMPORT int GdiplusStartup(u64*, const startup_input*, startup_output*);
IMPORT void GdiplusShutdown(u64);
IMPORT int GdipCreateBitmapFromScan0(int, int, int, u32, void*, void**);
IMPORT int GdipGetImageGraphicsContext(void*, void**);
IMPORT int GdipCreateFromHDC(handle, void**);
IMPORT int GdipDeleteGraphics(void*);
IMPORT int GdipGraphicsClear(void*, u32);
IMPORT int GdipCreateSolidFill(u32, void**);
IMPORT int GdipDeleteBrush(void*);
IMPORT int GdipFillRectangleI(void*, void*, int, int, int, int);
IMPORT int GdipCreatePen1(u32, float, u32, void**);
IMPORT int GdipDeletePen(void*);
IMPORT int GdipDrawLineI(void*, void*, int, int, int, int);
IMPORT int GdipBitmapGetPixel(void*, int, int, u32*);
IMPORT int GdipBitmapSetPixel(void*, int, int, u32);
IMPORT int GdipBitmapLockBits(void*, const recti*, u32, u32, bitmap_data*);
IMPORT int GdipBitmapUnlockBits(void*, bitmap_data*);
IMPORT int GdipDisposeImage(void*);
IMPORT int GdipGetImageWidth(void*, u32*);
IMPORT int GdipGetImagePixelFormat(void*, u32*);
IMPORT int GdipCreateMatrix2(float, float, float, float, float, float, void**);
IMPORT int GdipRotateMatrix(void*, float, int);
IMPORT int GdipTransformMatrixPoints(void*, pointf*, int);
IMPORT int GdipInvertMatrix(void*);
IMPORT int GdipDeleteMatrix(void*);
IMPORT int GdipCreatePath(int, void**);
IMPORT int GdipAddPathRectangle(void*, float, float, float, float);
IMPORT int GdipAddPathEllipse(void*, float, float, float, float);
IMPORT int GdipGetPointCount(void*, int*);
IMPORT int GdipGetPathWorldBounds(void*, rectf*, const void*, const void*);
IMPORT int GdipIsVisiblePathPoint(void*, float, float, void*, int*);
IMPORT int GdipDeletePath(void*);
IMPORT int GdipCreateRegionRectI(const recti*, void**);
IMPORT int GdipCombineRegionRectI(void*, const recti*, int);
IMPORT int GdipIsVisibleRegionPointI(void*, int, int, void*, int*);
IMPORT int GdipGetRegionBoundsI(void*, void*, recti*);
IMPORT int GdipDeleteRegion(void*);
IMPORT int GdipSetClipRectI(void*, int, int, int, int, int);
IMPORT int GdipResetClip(void*);
IMPORT int GdipCreateFontFamilyFromName(const u16*, void*, void**);
IMPORT int GdipDeleteFontFamily(void*);
IMPORT int GdipCreateFont(void*, float, int, int, void**);
IMPORT int GdipDeleteFont(void*);
IMPORT int GdipMeasureString(void*, const u16*, int, void*, const rectf*, void*, rectf*, int*, int*);
IMPORT int GdipDrawString(void*, const u16*, int, void*, const rectf*, void*, void*);
IMPORT int GdipGetImageEncodersSize(u32*, u32*);
IMPORT int GdipGetImageEncoders(u32, u32, codec_info*);
IMPORT int GdipSaveImageToFile(void*, const u16*, const guid*, const void*);
IMPORT int GdipLoadImageFromFile(const u16*, void**);
IMPORT int GdipCreateHatchBrush(int, u32, u32, void**);
IMPORT int GdipCreateTexture(void*, int, void**);
IMPORT int GdipSetPageUnit(void*, int);
IMPORT int GdipSetPageScale(void*, float);
IMPORT int GdipSetPenDashStyle(void*, int);
IMPORT int GdipSetInterpolationMode(void*, int);
IMPORT int GdipSetCompositingMode(void*, int);
IMPORT int GdipDrawImageRectRectI(void*, void*, int, int, int, int, int, int, int, int, int, void*, void*, void*);
IMPORT int GdipGetDC(void*, handle*);
IMPORT int GdipReleaseDC(void*, handle);
IMPORT int GdipSaveGraphics(void*, u32*);
IMPORT int GdipRestoreGraphics(void*, u32);
IMPORT int GdipTranslateWorldTransform(void*, float, float, int);
IMPORT u32 SetPixel(handle, int, int, u32);
IMPORT handle CreateCompatibleDC(handle);
IMPORT handle CreateDIBSection(handle, const bitmap_header*, u32, void**, handle, u32);
IMPORT handle SelectObject(handle, handle);
IMPORT int DeleteObject(handle);
IMPORT int DeleteDC(handle);
IMPORT u32 GetPixel(handle, int, int);

enum { ARGB32 = 0x26200a, RGB24 = 0x21808, UNIT_PIXEL = 2 };
enum { BLUE = 0xff0000ffu, RED = 0xffff0000u, GREEN = 0xff00ff00u, BLACK = 0xff000000u };

static u32 shared[4 * 4];
static u8 encoders[8192];
static int near(float a, float b) { float d = a - b; return d < 0.01f && d > -0.01f; }
static int same(const u16* a, const u16* b) {
    while (*a && *a == *b) { ++a; ++b; }
    return *a == *b;
}

static u32 at(void* bitmap, int x, int y) {
    u32 color = 0x12345678;
    return GdipBitmapGetPixel(bitmap, x, y, &color) ? 0x12345678 : color;
}

// Brushes, pens in page units, scaled pictures, and a DC lent by a bitmap.
static int drawing(void) {
    void *canvas = 0, *g = 0, *brush = 0, *pen = 0, *small = 0;
    if (GdipCreateBitmapFromScan0(16, 16, 0, ARGB32, 0, &canvas) || GdipGetImageGraphicsContext(canvas, &g)) return 70;
    // HatchStyleHorizontal has one line in eight rows.
    if (GdipCreateHatchBrush(0, BLACK, RED, &brush) || GdipFillRectangleI(g, brush, 0, 0, 16, 16) || GdipDeleteBrush(brush)) return 71;
    if (at(canvas, 3, 0) != BLACK || at(canvas, 3, 1) != RED || at(canvas, 9, 8) != BLACK || at(canvas, 9, 15) != RED) return 72;
    // A pen in pixels keeps its width whatever the page's scale is.
    u32 state = 0;
    if (GdipGraphicsClear(g, BLUE) || GdipSaveGraphics(g, &state) || GdipSetPageUnit(g, UNIT_PIXEL) || GdipSetPageScale(g, 4)) return 73;
    if (GdipCreatePen1(GREEN, 2, UNIT_PIXEL, &pen) || GdipDrawLineI(g, pen, 2, 0, 2, 4) || GdipDeletePen(pen)) return 74;
    if (at(canvas, 6, 5) != BLUE || at(canvas, 7, 5) != GREEN || at(canvas, 8, 5) != GREEN || at(canvas, 9, 5) != BLUE) return 75;
    if (GdipRestoreGraphics(g, state) || GdipTranslateWorldTransform(g, 1, 0, 0) || GdipRestoreGraphics(g, state)) return 76;
    // Dashes of one pixel: three on, one off.
    if (GdipGraphicsClear(g, BLUE) || GdipCreatePen1(GREEN, 1, 0, &pen) || GdipSetPenDashStyle(pen, 1)) return 77;
    if (GdipTranslateWorldTransform(g, -1, 0, 0) || GdipDrawLineI(g, pen, 0, 2, 12, 2) || GdipDeletePen(pen)) return 78;
    int on = 0;
    for (int x = 0; x < 12; ++x) on += at(canvas, x, 2) == GREEN;
    if (on < 7 || on > 9) return 79;
    // A picture of 2 by 1 pixels drawn 8 by 4 without smoothing.
    if (GdipCreateBitmapFromScan0(2, 1, 0, ARGB32, 0, &small) || GdipBitmapSetPixel(small, 0, 0, RED) ||
        GdipBitmapSetPixel(small, 1, 0, 0x8000ff00u)) return 80;
    if (GdipSetInterpolationMode(g, 5) || GdipGraphicsClear(g, BLUE) ||
        GdipDrawImageRectRectI(g, small, 1, 0, 8, 4, 0, 0, 2, 1, UNIT_PIXEL, 0, 0, 0)) return 81;
    if (at(canvas, 1, 1) != RED || at(canvas, 9, 1) != BLUE) return 82;
    u32 half = at(canvas, 6, 1); // half green over blue
    if (half >> 24 != 255 || (half >> 8 & 255) < 126 || (half >> 8 & 255) > 130 || (half & 255) < 125 || (half & 255) > 129) return 83;
    // The same picture as a texture, copied with its alpha.
    if (GdipCreateTexture(small, 0, &brush) || GdipSetCompositingMode(g, 1) || GdipFillRectangleI(g, brush, 1, 8, 8, 4) ||
        GdipDeleteBrush(brush) || GdipDisposeImage(small)) return 84;
    if (at(canvas, 1, 9) == at(canvas, 2, 9) || at(canvas, 1, 9) != at(canvas, 3, 9)) return 85;
    // What GDI draws on a lent DC arrives with the release.
    handle dc = 0;
    if (GdipGraphicsClear(g, BLUE) || GdipGetDC(g, &dc) || !dc) return 86;
    if (GdipGraphicsClear(g, RED) != 4) return 87; // ObjectBusy
    SetPixel(dc, 3, 3, 0x0000ff);
    if (GdipReleaseDC(g, dc) || at(canvas, 3, 3) != RED || at(canvas, 4, 3) != BLUE) return 88;
    if (GdipDeleteGraphics(g) || GdipDisposeImage(canvas)) return 89;
    return 0;
}

int entry(void) {
    u64 token = 0;
    startup_input input = {9, 0, 0, 0};
    startup_output output;
    if (GdiplusStartup(&token, &input, 0) != 17) return 1;
    input.version = 1;
    input.no_thread = 1;
    if (GdiplusStartup(&token, &input, &output) || !token || !output.hook || !output.unhook) return 2;

    // Owned bitmap: clear, fill, stroke and read back.
    void *bitmap = 0, *graphics = 0, *red = 0, *black = 0, *pen = 0;
    if (GdipCreateBitmapFromScan0(16, 16, 0, ARGB32, 0, &bitmap) || !bitmap) return 3;
    if (GdipGetImageGraphicsContext(bitmap, &graphics) || GdipGraphicsClear(graphics, BLUE)) return 4;
    if (GdipCreateSolidFill(RED, &red) || GdipCreateSolidFill(BLACK, &black)) return 5;
    if (GdipFillRectangleI(graphics, red, 4, 4, 8, 8)) return 6;
    if (GdipCreatePen1(GREEN, 1.0f, UNIT_PIXEL, &pen) || GdipDrawLineI(graphics, pen, 0, 15, 15, 15)) return 7;
    u32 pixel = 0;
    if (GdipBitmapGetPixel(bitmap, 2, 2, &pixel) || pixel != BLUE) return 8;
    if (GdipBitmapGetPixel(bitmap, 6, 6, &pixel) || pixel != RED) return 9;
    if (GdipBitmapGetPixel(bitmap, 8, 15, &pixel) || pixel != GREEN) return 10;
    if (GdipBitmapGetPixel(bitmap, 16, 0, &pixel) != 2 || GdipDeleteBrush(0) != 2) return 11;

    // Clipping limits drawing; resetting restores it.
    if (GdipSetClipRectI(graphics, 0, 0, 2, 2, 0) || GdipFillRectangleI(graphics, black, 0, 0, 16, 16)) return 12;
    if (GdipBitmapGetPixel(bitmap, 1, 1, &pixel) || pixel != BLACK) return 13;
    if (GdipBitmapGetPixel(bitmap, 3, 3, &pixel) || pixel != BLUE) return 14;
    if (GdipResetClip(graphics)) return 15;

    // LockBits converts to the requested format, and writes back on unlock.
    recti area = {4, 4, 2, 2};
    bitmap_data data;
    if (GdipBitmapLockBits(bitmap, &area, 3, RGB24, &data) || data.width != 2 || data.stride != 8) return 16;
    u8* bytes = data.scan;
    if (bytes[0] != 0 || bytes[1] != 0 || bytes[2] != 255) return 17;
    bytes[3] = 255; bytes[4] = 0; bytes[5] = 0; // pixel (5,4) becomes blue
    if (GdipBitmapGetPixel(bitmap, 4, 4, &pixel) != 8) return 18; // WrongState while locked
    if (GdipBitmapUnlockBits(bitmap, &data)) return 19;
    if (GdipBitmapGetPixel(bitmap, 5, 4, &pixel) || pixel != BLUE) return 20;

    // A bitmap over caller memory shares it in both directions.
    void *wrapped = 0, *wrapped_graphics = 0;
    shared[5] = GREEN;
    if (GdipCreateBitmapFromScan0(4, 4, 16, ARGB32, shared, &wrapped)) return 21;
    if (GdipBitmapGetPixel(wrapped, 1, 1, &pixel) || pixel != GREEN) return 22;
    if (GdipGetImageGraphicsContext(wrapped, &wrapped_graphics) ||
        GdipFillRectangleI(wrapped_graphics, red, 0, 0, 1, 1)) return 23;
    if (shared[0] != RED || shared[5] != GREEN) return 24;
    shared[15] = BLACK;
    if (GdipBitmapGetPixel(wrapped, 3, 3, &pixel) || pixel != BLACK) return 25;
    if (GdipDeleteGraphics(wrapped_graphics) || GdipDisposeImage(wrapped)) return 26;

    // Matrices use row vectors: translate, then rotate 90 degrees clockwise.
    void* matrix = 0;
    pointf point = {1, 0};
    if (GdipCreateMatrix2(1, 0, 0, 1, 10, 20, &matrix) || GdipRotateMatrix(matrix, 90, 1)) return 27;
    if (GdipTransformMatrixPoints(matrix, &point, 1) || !near(point.x, -20) || !near(point.y, 11)) return 28;
    if (GdipInvertMatrix(matrix) || GdipTransformMatrixPoints(matrix, &point, 1) ||
        !near(point.x, 1) || !near(point.y, 0) || GdipDeleteMatrix(matrix)) return 29;

    // Paths and regions.
    void* path = 0;
    rectf bounds;
    int count = 0, visible = 0;
    if (GdipCreatePath(0, &path) || GdipAddPathRectangle(path, 1, 2, 3, 4)) return 30;
    if (GdipGetPointCount(path, &count) || count != 4) return 31;
    if (GdipGetPathWorldBounds(path, &bounds, 0, 0) || !near(bounds.x, 1) || !near(bounds.y, 2) ||
        !near(bounds.w, 3) || !near(bounds.h, 4)) return 32;
    if (GdipAddPathEllipse(path, 10, 10, 4, 4) || GdipGetPointCount(path, &count) || count != 17) return 33;
    if (GdipIsVisiblePathPoint(path, 12, 12, 0, &visible) || !visible) return 34;
    if (GdipIsVisiblePathPoint(path, 8, 8, 0, &visible) || visible || GdipDeletePath(path)) return 35;
    void* region = 0;
    recti box = {0, 0, 10, 10}, cut = {5, 0, 10, 10}, got;
    if (GdipCreateRegionRectI(&box, &region) || GdipCombineRegionRectI(region, &cut, 4)) return 36; // exclude
    if (GdipIsVisibleRegionPointI(region, 2, 2, 0, &visible) || !visible) return 37;
    if (GdipIsVisibleRegionPointI(region, 7, 2, 0, &visible) || visible) return 38;
    if (GdipCombineRegionRectI(region, &cut, 2) || GdipGetRegionBoundsI(region, graphics, &got) ||
        got.x != 0 || got.w != 15 || got.h != 10 || GdipDeleteRegion(region)) return 39; // union

    // Text: measurement and drawing with a substituted family.
    void *family = 0, *font = 0;
    rectf layout = {0, 0, 0, 0}, measured;
    int fitted = 0, lines = 0;
    if (GdipCreateFontFamilyFromName(W("Arial"), 0, &family) || GdipCreateFont(family, 12, 0, UNIT_PIXEL, &font)) return 40;
    if (GdipMeasureString(graphics, W("Hello"), -1, font, &layout, 0, &measured, &fitted, &lines)) return 41;
    if (fitted != 5 || lines != 1 || measured.w < 20 || measured.w > 60 || measured.h < 10 || measured.h > 24) return 42;
    rectf two = {0, 0, measured.w + 2, 100};
    if (GdipMeasureString(graphics, W("Hello Hello"), -1, font, &two, 0, &measured, &fitted, &lines) ||
        lines != 2 || fitted != 11) return 43;
    void* canvas = 0;
    void* canvas_graphics = 0;
    if (GdipCreateBitmapFromScan0(40, 20, 0, ARGB32, 0, &canvas) || GdipGetImageGraphicsContext(canvas, &canvas_graphics)) return 44;
    rectf where = {0, 0, 40, 20};
    if (GdipGraphicsClear(canvas_graphics, 0xffffffffu) || GdipDrawString(canvas_graphics, W("Hi"), 2, font, &where, 0, black)) return 45;
    int inked = 0;
    for (int y = 0; y < 20; ++y)
        for (int x = 0; x < 40; ++x)
            if (!GdipBitmapGetPixel(canvas, x, y, &pixel) && pixel != 0xffffffffu) ++inked;
    if (inked < 4) return 46;
    if (GdipDeleteGraphics(canvas_graphics) || GdipDisposeImage(canvas)) return 47;
    if (GdipDeleteFont(font) || GdipDeleteFontFamily(family)) return 48;

    // Encoders and a PNG round trip.
    u32 encoder_count = 0, size = 0;
    if (GdipGetImageEncodersSize(&encoder_count, &size) || encoder_count != 5 || size > sizeof(encoders)) return 49;
    codec_info* codecs = (codec_info*)encoders;
    if (GdipGetImageEncoders(encoder_count, size, codecs)) return 50;
    const guid* png = 0;
    for (u32 i = 0; i < encoder_count; ++i)
        if (same(codecs[i].mime, W("image/png")) && (codecs[i].flags & 1)) png = &codecs[i].clsid;
    if (!png) return 51;
    if (GdipSaveImageToFile(bitmap, W("C:\\gdiplus.png"), png, 0)) return 52;
    void* loaded = 0;
    u32 width = 0, format = 0;
    if (GdipLoadImageFromFile(W("C:\\gdiplus.png"), &loaded) || GdipGetImageWidth(loaded, &width) || width != 16) return 53;
    if (GdipGetImagePixelFormat(loaded, &format) || format != ARGB32) return 54;
    if (GdipBitmapGetPixel(loaded, 6, 6, &pixel) || pixel != RED) return 55;
    void* missing = (void*)1;
    if (GdipLoadImageFromFile(W("C:\\missing.png"), &missing) != 3 || missing) return 56; // OutOfMemory

    // Drawing on a GDI memory DC writes through to its DIB section.
    bitmap_header header = {40, 8, -8, 1, 32, 0, 0, 0, 0, 0, 0};
    void* bits = 0;
    handle dc = CreateCompatibleDC(0);
    handle section = CreateDIBSection(dc, &header, 0, &bits, 0, 0);
    if (!dc || !section) return 57;
    handle old = SelectObject(dc, section);
    void* dc_graphics = 0;
    if (GdipCreateFromHDC(dc, &dc_graphics) || GdipFillRectangleI(dc_graphics, red, 0, 0, 4, 4)) return 58;
    if (GdipDeleteGraphics(dc_graphics)) return 59;
    if (GetPixel(dc, 1, 1) != 0x0000ff || GetPixel(dc, 6, 6) != 0) return 60;
    SelectObject(dc, old);
    DeleteObject(section);
    DeleteDC(dc);

    if (GdipDeletePen(pen) || GdipDeleteBrush(red) || GdipDeleteBrush(black)) return 61;
    if (GdipDeleteGraphics(graphics) || GdipDisposeImage(bitmap) || GdipDisposeImage(loaded)) return 62;
    const int failed = drawing();
    if (failed) return failed;
    GdiplusShutdown(token);
    if (GdipCreateSolidFill(RED, &red) != 18) return 64; // GdiplusNotInitialized
    return PRINT("GDI+ flat API OK\n") ? 0 : 63;
}
