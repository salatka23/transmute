// Bitmap formats and transfers beyond plain true-colour blits: paletted
// DIB sections and colour tables, device bitmap bits, gradients, masked and
// colour-keyed blits, icons and cursors built from memory, and image list
// editing and drawing.
#include "api.h"

typedef struct { u32 size; int width, height; u16 planes, depth; u32 compression, image_size; int xres, yres; u32 used, important; } bitmap_header;
typedef struct { bitmap_header header; u32 colors[4]; } bitmap_info4;
typedef struct { int type, width, height, width_bytes; u16 planes, depth; u32 pad; void *bits; } bitmap;
typedef struct { int x, y; u16 red, green, blue, alpha; } trivertex;
typedef struct { u32 upper_left, lower_right; } gradient_rect;
typedef struct { u32 a, b, c; } gradient_triangle;
typedef struct { int icon; u32 hot_x, hot_y; handle mask, color; } icon_info;
typedef struct {
    u32 size; handle list; int index; handle dc; int x, y, cx, cy, x_bitmap, y_bitmap;
    u32 background, foreground, style, rop, state, frame, effect;
} draw_params;

IMPORT handle CreateCompatibleDC(handle);
IMPORT int DeleteDC(handle);
IMPORT handle CreateDIBSection(handle, const void*, u32, void**, handle, u32);
IMPORT handle SelectObject(handle, handle);
IMPORT int DeleteObject(handle);
IMPORT u32 GetPixel(handle, int, int);
IMPORT u32 SetPixel(handle, int, int, u32);
IMPORT int PatBlt(handle, int, int, int, int, u32);
IMPORT int BitBlt(handle, int, int, int, int, handle, int, int, u32);
IMPORT handle CreateBitmap(int, int, u32, u32, const void*);
IMPORT handle CreateBitmapIndirect(const bitmap*);
IMPORT int GetBitmapBits(handle, int, void*);
IMPORT int SetBitmapBits(handle, u32, const void*);
IMPORT u32 GetDIBColorTable(handle, u32, u32, u32*);
IMPORT u32 SetDIBColorTable(handle, u32, u32, const u32*);
IMPORT handle CreateDIBitmap(handle, const bitmap_header*, u32, const void*, const void*, u32);
IMPORT int MaskBlt(handle, int, int, int, int, handle, int, int, handle, int, int, u32);
IMPORT int GetObjectW(handle, int, void*);
IMPORT int GradientFill(handle, const trivertex*, u32, const void*, u32, u32);
IMPORT int TransparentBlt(handle, int, int, int, int, handle, int, int, int, int, u32);
IMPORT handle CreateIconFromResourceEx(const void*, u32, int, u32, int, int, u32);
IMPORT handle CreateCursor(handle, int, int, int, int, const void*, const void*);
IMPORT handle CreateIcon(handle, int, int, u8, u8, const void*, const void*);
IMPORT handle CopyImage(handle, u32, int, int, u32);
IMPORT int GetIconInfo(handle, icon_info*);
IMPORT int DrawIconEx(handle, int, int, handle, int, int, u32, handle, u32);
IMPORT int DestroyIcon(handle);
IMPORT int DestroyCursor(handle);
IMPORT handle ImageList_Create(int, int, u32, int, int);
IMPORT int ImageList_Add(handle, handle, handle);
IMPORT int ImageList_Copy(handle, int, handle, int, u32);
IMPORT int ImageList_Replace(handle, int, handle, handle);
IMPORT int ImageList_DrawEx(handle, int, handle, int, int, int, int, u32, u32, u32);
IMPORT int ImageList_DrawIndirect(draw_params*);
IMPORT u32 ImageList_SetBkColor(handle, u32);
IMPORT u32 ImageList_GetBkColor(handle);
IMPORT int ImageList_SetImageCount(handle, u32);
IMPORT int ImageList_GetImageCount(handle);
IMPORT int ImageList_Destroy(handle);

static handle true_colour(int width, int height, void **bits) {
    bitmap_header header = {sizeof(header), width, -height, 1, 32, 0, 0, 0, 0, 0, 0};
    return CreateDIBSection(0, &header, 0, bits, 0, 0);
}

static handle solid(handle dc, int width, int height, u32 color) {
    void *bits;
    handle bm = true_colour(width, height, &bits);
    handle old = SelectObject(dc, bm);
    for (int y = 0; y < height; ++y)
        for (int x = 0; x < width; ++x) SetPixel(dc, x, y, color);
    SelectObject(dc, old);
    return bm;
}

static int near(u32 a, u32 b, int tolerance) {
    for (int shift = 0; shift < 24; shift += 8) {
        int d = (int)((a >> shift) & 255) - (int)((b >> shift) & 255);
        if (d < -tolerance || d > tolerance) return 0;
    }
    return 1;
}

int entry(void) {
    handle dc = CreateCompatibleDC(0), other = CreateCompatibleDC(0);
    if (!dc || !other) return 1;

    // An 8 bpp section shows its colour table and stores nearest indices.
    bitmap_info4 info = {{sizeof(bitmap_header), 4, -2, 1, 8, 0, 0, 0, 0, 4, 0},
                         {0x000000, 0xff0000, 0x00ff00, 0x0000ff}}; // RGBQUAD: black, red, green, blue
    u8 *indices = 0;
    handle paletted = CreateDIBSection(dc, &info, 0, (void**)&indices, 0, 0);
    if (!paletted || !indices) return 2;
    handle old = SelectObject(dc, paletted);
    indices[0] = 1; indices[1] = 2; indices[2] = 3; indices[3] = 0;
    if (GetPixel(dc, 0, 0) != 0x0000ff || GetPixel(dc, 1, 0) != 0x00ff00 || GetPixel(dc, 2, 0) != 0xff0000 ||
        GetPixel(dc, 3, 0) != 0) return 3;
    SetPixel(dc, 0, 1, 0x0000f0); // nearest is red, entry 1
    if (indices[4] != 1) return 4;
    u32 table[4];
    if (GetDIBColorTable(dc, 0, 4, table) != 4 || table[1] != 0xff0000 || GetDIBColorTable(dc, 4, 1, table) != 1 ||
        table[0] || GetDIBColorTable(dc, 256, 1, table)) return 5; // the table is always complete
    const u32 yellow = 0xffff00; // RGBQUAD: red and green
    if (SetDIBColorTable(dc, 3, 1, &yellow) != 1 || GetPixel(dc, 2, 0) != 0x00ffff) return 6;
    bitmap object;
    if (GetObjectW(paletted, sizeof(object), &object) != sizeof(object) || object.depth != 8) return 7;
    SelectObject(dc, old);

    // A 1 bpp section maps each bit through its two-entry table.
    bitmap_info4 mono_info = {{sizeof(bitmap_header), 8, 1, 1, 1, 0, 0, 0, 0, 2, 0}, {0x000000, 0x0000ff}};
    u8 *mono_bits = 0;
    handle mono = CreateDIBSection(dc, &mono_info, 0, (void**)&mono_bits, 0, 0);
    if (!mono) return 8;
    old = SelectObject(dc, mono);
    mono_bits[0] = 0x81;
    if (GetPixel(dc, 0, 0) != 0xff0000 || GetPixel(dc, 1, 0) != 0 || GetPixel(dc, 7, 0) != 0xff0000) return 9;
    SelectObject(dc, old);

    // Device bitmap bits are top-down rows at the bitmap depth.
    u32 pixels[8] = {0x000000ff, 0x0000ff00, 0x00ff0000, 0x00ffffff, 1, 2, 3, 4};
    handle device = CreateBitmap(4, 2, 1, 32, 0);
    if (SetBitmapBits(device, sizeof(pixels), pixels) != sizeof(pixels)) return 10;
    old = SelectObject(dc, device);
    if (GetPixel(dc, 0, 0) != 0xff0000 || GetPixel(dc, 2, 0) != 0x0000ff || GetPixel(dc, 3, 0) != 0xffffff) return 11;
    SetPixel(dc, 1, 1, 0x123456);
    u32 copy[8] = {0};
    if (GetBitmapBits(device, sizeof(copy), copy) != sizeof(copy) || copy[5] != 0x563412 || copy[0] != 0xff) return 12;
    SelectObject(dc, old);
    bitmap described = {0, 16, 8, 64, 1, 32, 0, 0};
    handle indirect = CreateBitmapIndirect(&described);
    if (!indirect || GetObjectW(indirect, sizeof(object), &object) != sizeof(object) || object.width != 16 ||
        object.height != 8 || object.depth != 32) return 13;

    // CreateDIBitmap converts a paletted DIB into a device bitmap.
    void *screen_bits;
    handle screen = true_colour(8, 8, &screen_bits);
    old = SelectObject(dc, screen);
    bitmap_info4 packed = {{sizeof(bitmap_header), 4, 1, 1, 8, 0, 0, 0, 0, 4, 0},
                           {0x000000, 0xff0000, 0x00ff00, 0x0000ff}};
    u8 row[4] = {3, 2, 1, 0};
    handle converted = CreateDIBitmap(dc, &packed.header, 4, row, &packed, 0);
    if (!converted) return 14;
    handle old_other = SelectObject(other, converted);
    if (GetPixel(other, 0, 0) != 0xff0000 || GetPixel(other, 2, 0) != 0x0000ff) return 15;
    SelectObject(other, old_other);
    SelectObject(dc, old);

    // Gradients interpolate between vertices.
    void *canvas_bits;
    handle canvas = true_colour(100, 100, &canvas_bits);
    old = SelectObject(dc, canvas);
    PatBlt(dc, 0, 0, 100, 100, 0x00ff0062); // WHITENESS
    trivertex vertices[3] = {{0, 0, 0xff00, 0, 0, 0}, {100, 10, 0, 0, 0xff00, 0}, {50, 90, 0, 0xff00, 0, 0}};
    gradient_rect span = {0, 1};
    if (!GradientFill(dc, vertices, 2, &span, 1, 0)) return 16;
    if (!near(GetPixel(dc, 0, 5), 0x0000ff, 3) || !near(GetPixel(dc, 99, 5), 0xff0000, 3) ||
        !near(GetPixel(dc, 50, 5), 0x7f0080, 6) || GetPixel(dc, 50, 20) != 0xffffff) return 17;
    trivertex corners[3] = {{0, 20, 0xff00, 0, 0, 0}, {99, 20, 0xff00, 0, 0, 0}, {50, 99, 0, 0xff00, 0, 0}};
    gradient_triangle triangle = {0, 1, 2};
    if (!GradientFill(dc, corners, 3, &triangle, 1, 2)) return 18;
    if (!near(GetPixel(dc, 50, 21), 0x0000ff, 8) || !near(GetPixel(dc, 50, 98), 0x00ff00, 8) ||
        GetPixel(dc, 2, 90) != 0xffffff) return 19;
    if (GradientFill(dc, vertices, 2, &span, 1, 7)) return 20;

    // MaskBlt copies the source where the mask is set and keeps the
    // destination elsewhere (MAKEROP4(SRCCOPY, dest)).
    handle green = solid(other, 8, 8, 0x00ff00);
    old_other = SelectObject(other, green);
    static const u16 mask_rows[8] = {0x00f0, 0x00f0, 0x00f0, 0x00f0, 0x00f0, 0x00f0, 0x00f0, 0x00f0};
    handle mask = CreateBitmap(8, 8, 1, 1, mask_rows);
    PatBlt(dc, 0, 0, 100, 100, 0x00ff0062);
    if (!MaskBlt(dc, 10, 10, 8, 8, other, 0, 0, mask, 0, 0, 0xaacc0020)) return 21;
    if (GetPixel(dc, 10, 10) != 0x00ff00 || GetPixel(dc, 13, 17) != 0x00ff00 || GetPixel(dc, 14, 10) != 0xffffff ||
        GetPixel(dc, 9, 10) != 0xffffff) return 22;
    handle colour_mask = CreateBitmap(8, 8, 1, 32, 0);
    if (MaskBlt(dc, 0, 0, 8, 8, other, 0, 0, colour_mask, 0, 0, 0xaacc0020)) return 23;

    // TransparentBlt skips the key colour.
    SetPixel(other, 1, 1, 0xff00ff);
    PatBlt(dc, 0, 0, 100, 100, 0x00ff0062);
    if (!TransparentBlt(dc, 0, 0, 16, 16, other, 0, 0, 8, 8, 0xff00ff)) return 24;
    if (GetPixel(dc, 0, 0) != 0x00ff00 || GetPixel(dc, 2, 2) != 0xffffff || GetPixel(dc, 15, 15) != 0x00ff00) return 25;
    SelectObject(other, old_other);

    // Cursors from planes keep their hotspot; icons from resource bits draw.
    u8 and_plane[32 * 4], xor_plane[32 * 4];
    for (int i = 0; i < 32 * 4; ++i) { and_plane[i] = 0xff; xor_plane[i] = 0; }
    and_plane[0] = 0; // the first eight pixels are opaque black
    handle cursor = CreateCursor(0, 3, 5, 32, 32, and_plane, xor_plane);
    icon_info facts;
    if (!cursor || !GetIconInfo(cursor, &facts) || facts.icon || facts.hot_x != 3 || facts.hot_y != 5) return 26;
    if (!DestroyCursor(cursor)) return 27;
    u8 colour_plane[4 * 4 * 3];
    for (int i = 0; i < 48; i += 3) { colour_plane[i] = 0; colour_plane[i + 1] = 0; colour_plane[i + 2] = 0xff; }
    u16 icon_and[4] = {0, 0, 0, 0};
    handle made = CreateIcon(0, 4, 4, 1, 24, icon_and, colour_plane);
    if (!made || !GetIconInfo(made, &facts) || !facts.icon) return 28;

    struct { bitmap_header header; u32 colors[16 * 16]; u8 mask[16 * 4]; } resource;
    bitmap_header icon_header = {sizeof(bitmap_header), 16, 32, 1, 32, 0, 0, 0, 0, 0, 0};
    resource.header = icon_header;
    for (int i = 0; i < 256; ++i) resource.colors[i] = 0xff0000ff; // opaque blue BGRA
    for (int i = 0; i < 64; ++i) resource.mask[i] = 0;
    handle from_bits = CreateIconFromResourceEx(&resource, sizeof(resource), 1, 0x00030000, 0, 0, 0);
    if (!from_bits) return 29;
    PatBlt(dc, 0, 0, 100, 100, 0x00ff0062);
    if (!DrawIconEx(dc, 0, 0, from_bits, 0, 0, 0, 0, 3) || GetPixel(dc, 8, 8) != 0xff0000 || GetPixel(dc, 20, 20) != 0xffffff) return 30;
    handle bigger = CopyImage(from_bits, 1, 32, 32, 0);
    if (!bigger || !DrawIconEx(dc, 40, 40, bigger, 0, 0, 0, 0, 3) || GetPixel(dc, 70, 70) != 0xff0000) return 31;
    if (CreateIconFromResourceEx(&resource, 8, 1, 0x00030000, 0, 0, 0)) return 32;
    handle stretched = CopyImage(green, 0, 4, 2, 0);
    if (!stretched || GetObjectW(stretched, sizeof(object), &object) != sizeof(object) || object.width != 4 || object.height != 2) return 33;

    // Image lists: swap, replace, draw scaled, draw indirectly, resize.
    handle list = ImageList_Create(8, 8, 0x21, 2, 2); // ILC_COLOR32 | ILC_MASK
    handle red = solid(other, 8, 8, 0x0000ff), blue = solid(other, 8, 8, 0xff0000);
    if (ImageList_Add(list, red, 0) != 0 || ImageList_Add(list, green, 0) != 1) return 34;
    if (!ImageList_Copy(list, 0, list, 1, 1)) return 35; // ILCF_SWAP
    PatBlt(dc, 0, 0, 100, 100, 0x00ff0062);
    if (!ImageList_DrawEx(list, 0, dc, 0, 0, 16, 16, 0xffffffff, 0xffffffff, 0) || GetPixel(dc, 15, 15) != 0x00ff00) return 36;
    if (!ImageList_Replace(list, 1, blue, 0)) return 37;
    draw_params params = {sizeof(params), list, 1, dc, 20, 20, 0, 0, 0, 0, 0xffffffff, 0xffffffff, 0, 0, 0, 0, 0};
    if (!ImageList_DrawIndirect(&params) || GetPixel(dc, 27, 27) != 0xff0000 || GetPixel(dc, 28, 28) != 0xffffff) return 38;
    if (ImageList_SetBkColor(list, 0x00ffff) != 0xffffffff || ImageList_GetBkColor(list) != 0x00ffff) return 39;
    if (!ImageList_SetImageCount(list, 5) || ImageList_GetImageCount(list) != 5) return 40;
    if (ImageList_Copy(list, 0, list, 9, 0)) return 41;

    if (!ImageList_Destroy(list) || !DestroyIcon(from_bits) || !DestroyIcon(bigger) || !DestroyIcon(made)) return 42;
    SelectObject(dc, old);
    DeleteObject(paletted); DeleteObject(mono); DeleteObject(device); DeleteObject(indirect);
    DeleteObject(screen); DeleteObject(converted); DeleteObject(canvas); DeleteObject(green);
    DeleteObject(mask); DeleteObject(colour_mask); DeleteObject(stretched); DeleteObject(red); DeleteObject(blue);
    if (!DeleteDC(dc) || !DeleteDC(other)) return 43;
    return PRINT("GUI imaging OK\n") ? 0 : 44;
}
