#include "api.h"

// DirectDraw the way programs of its time used it: version 7 in a window,
// with a clipper, color keys, stretching, GDI and overlapping copies, then
// version 2 in full screen, with a flip chain in 256 and in 65536 colors.
// Every pixel is checked in the surfaces and again in the window. Vtable
// slots follow the published interfaces; no SDK headers are used.
typedef struct { u32 a; u16 b, c; u8 d[8]; } guid;
IMPORT u32 DirectDrawCreate(const guid*, void**, void*);
IMPORT u32 DirectDrawCreateEx(const guid*, void**, const guid*, void*);
IMPORT u32 DirectDrawEnumerateA(int (*)(const guid*, char*, char*, void*), void*);
IMPORT handle CreateWindowExW(u32, const u16*, const u16*, u32, int, int, int, int, handle, handle, handle, handle);
IMPORT int DestroyWindow(handle);
IMPORT int GetWindowRect(handle, void*);
IMPORT handle GetDC(handle);
IMPORT int ReleaseDC(handle, handle);
IMPORT int FillRect(handle, const void*, handle);
IMPORT u32 GetPixel(handle, int, int);
IMPORT handle CreateSolidBrush(u32);
IMPORT int DeleteObject(handle);

int _fltused;

typedef struct object { void** vtable; } object;
#define F(o, n, t) ((t)(o)->vtable[n])
typedef u32 (*call0_fn)(object*);
#define DROP(o) F(o, 2, call0_fn)(o)

typedef struct { int left, top, right, bottom; } rect;
typedef struct { u32 size, flags, fourcc, bits, red, green, blue, alpha; } pixel_format;
typedef struct {
    u32 size, flags, height, width;
    int pitch;
    u32 back_buffers, mip_maps, alpha_bits, reserved, pad;
    void* bits;
    u32 keys[8];
    pixel_format format;
    u32 caps, caps2, caps3, caps4, stage, pad2;
} surface_desc;                       // DDSURFACEDESC2; the first 120 bytes are DDSURFACEDESC
typedef struct { u32 size, words[25], fill, rest[5]; } blt_fx;
_Static_assert(sizeof(surface_desc) == 136 && sizeof(blt_fx) == 128, "Win64 layouts");

typedef u32 (*query_fn)(object*, const guid*, object**);
typedef u32 (*create_fn)(object*, void*, object**, void*);
typedef u32 (*create_clipper_fn)(object*, u32, object**, void*);
typedef u32 (*create_palette_fn)(object*, u32, const u32*, object**, void*);
typedef u32 (*level_fn)(object*, handle, u32);
typedef u32 (*mode2_fn)(object*, u32, u32, u32, u32, u32);
typedef u32 (*set_window_fn)(object*, u32, handle);
typedef u32 (*set_object_fn)(object*, object*);
typedef u32 (*lock_fn)(object*, const rect*, surface_desc*, u32, handle);
typedef u32 (*unlock_fn)(object*, void*);
typedef u32 (*blt_fn)(object*, const rect*, object*, const rect*, u32, const blt_fx*);
typedef u32 (*blt_fast_fn)(object*, u32, u32, object*, const rect*, u32);
typedef u32 (*key_fn)(object*, u32, const u32*);
typedef u32 (*get_dc_fn)(object*, handle*);
typedef u32 (*release_dc_fn)(object*, handle);
typedef u32 (*attached_fn)(object*, const u32*, object**);
typedef u32 (*flip_fn)(object*, object*, u32);
typedef u32 (*entries_fn)(object*, u32, u32, u32, const u32*);

enum {
    CreateClipper = 4, CreatePalette = 5, CreateSurface = 6, SetCooperativeLevel = 20, SetDisplayMode = 21,
    Blt = 5, BltFast = 7, Flip = 11, GetAttachedSurface = 12, GetSurfaceDC = 17, IsLost = 24, Lock = 25,
    ReleaseSurfaceDC = 26, Restore = 27, SetClipper = 28, SetColorKey = 29, SetPalette = 31, Unlock = 32,
};

static const guid draw7 = {0x15e65ec0, 0x3b9c, 0x11d2, {0xb9, 0x2f, 0x00, 0x60, 0x97, 0x97, 0xea, 0x5b}};
static const guid draw2 = {0xb3a6f3e0, 0x2b43, 0x11cf, {0xa2, 0xde, 0x00, 0xaa, 0x00, 0xb9, 0x33, 0x56}};

#define CHECK(x) do { if (x) { PRINT("failed: " #x "\n"); return 1; } } while (0)
#define S(o, slot, type, ...) F(o, slot, type)(o, __VA_ARGS__)

static void* clear(void* p, u32 size) {
    for (u32 i = 0; i < size; ++i) ((volatile char*)p)[i] = 0;
    return p;
}

static u32 checked;
static int same(u32 got, u32 want) {
    if (got == want) { ++checked; return 1; }
    static const char digits[] = "0123456789abcdef";
    char text[18];
    for (int i = 0; i < 8; ++i) {
        text[i] = digits[(got >> (28 - 4 * i)) & 15];
        text[9 + i] = digits[(want >> (28 - 4 * i)) & 15];
    }
    text[8] = ' ';
    text[17] = '\n';
    print_text(text, 18);
    return 0;
}
static u32 swap(u32 color) { return (color & 255) << 16 | (color & 0xff00) | (color >> 16 & 255); }

static int count_driver(const guid* id, char* description, char* name, void* context) {
    (void)id; (void)description; (void)name;
    ++*(u32*)context;
    return 1;
}

static const u32 texels[4] = {0x00ff00, 0xffffff, 0x000000, 0xffff00};

// The picture of the first part, in 64x48 pixels.
static u32 scene(u32 x, u32 y) {
    if (y < 24) return x < 32 ? 0xff0000 : texels[(y >= 12) * 2 + (x >= 48)];
    // A sprite with a hole in every second cell of 8x6, over green.
    if (x < 32) return ((x / 8 + (y - 24) / 6) & 1) ? 0x0000ff : 0x008000;
    // GDI's rectangle, moved 4 pixels right and 2 down over itself.
    return x >= 40 && x < 56 && y >= 30 && y < 42 ? 0xffc0ff : 0x204060;
}

static int in_a_window(void) {
    handle window = CreateWindowExW(0, W("STATIC"), W("ddraw"), 0x90000000, 100, 80, 64, 48, 0, 0, GetModuleHandleW(0), 0);
    object *draw = 0, *primary = 0, *back = 0, *sprite = 0, *clipper = 0;
    CHECK(DirectDrawCreateEx(0, (void**)&draw, &draw7, 0) || !draw);
    CHECK(S(draw, SetCooperativeLevel, level_fn, window, 8)); // DDSCL_NORMAL
    surface_desc d;
    clear(&d, sizeof d);
    d.size = sizeof d;
    d.flags = 1;
    d.caps = 0x200;                                           // DDSCAPS_PRIMARYSURFACE
    CHECK(S(draw, CreateSurface, create_fn, &d, &primary, 0) || !primary);
    CHECK(S(draw, CreateClipper, create_clipper_fn, 0, &clipper, 0));
    CHECK(S(clipper, 8, set_window_fn, 0, window));
    CHECK(S(primary, SetClipper, set_object_fn, clipper));
    d.flags = 7;
    d.caps = 0x40;                                            // DDSCAPS_OFFSCREENPLAIN
    d.width = 64;
    d.height = 48;
    CHECK(S(draw, CreateSurface, create_fn, &d, &back, 0));
    d.width = d.height = 4;
    CHECK(S(draw, CreateSurface, create_fn, &d, &sprite, 0));

    blt_fx fx;
    clear(&fx, sizeof fx);
    fx.size = sizeof fx;
    const rect whole = {0, 0, 64, 48}, first = {0, 0, 32, 24}, second = {32, 0, 64, 24}, third = {0, 24, 32, 48};
    fx.fill = 0x204060;
    CHECK(S(back, Blt, blt_fn, &whole, 0, 0, 0x1000400, &fx)); // WAIT | COLORFILL
    fx.fill = 0xff0000;
    CHECK(S(back, Blt, blt_fn, &first, 0, 0, 0x1000400, &fx));
    fx.fill = 0x008000;
    CHECK(S(back, Blt, blt_fn, &third, 0, 0, 0x1000400, &fx));

    d.size = sizeof d;
    CHECK(S(sprite, Lock, lock_fn, 0, &d, 1, 0) || !d.bits || d.pitch < 16);
    for (u32 i = 0; i < 4; ++i) ((u32*)((char*)d.bits + i / 2 * d.pitch))[i % 2] = texels[i];
    CHECK(S(sprite, Unlock, unlock_fn, 0));
    const rect corner = {0, 0, 2, 2}, half = {0, 0, 2, 3};
    CHECK(S(back, Blt, blt_fn, &second, sprite, &corner, 0x1000000, 0));

    CHECK(S(sprite, Lock, lock_fn, 0, &d, 1, 0));
    for (u32 i = 0; i < 16; ++i) ((u32*)((char*)d.bits + i / 4 * d.pitch))[i % 4] = (i / 4 + i % 4) & 1 ? 0x0000ff : 0xff00ff;
    CHECK(S(sprite, Unlock, unlock_fn, 0));
    const u32 key[2] = {0xff00ff, 0xff00ff};
    CHECK(S(sprite, SetColorKey, key_fn, 8, key));            // DDCKEY_SRCBLT
    CHECK(S(back, Blt, blt_fn, &third, sprite, 0, 0x1008000, 0)); // KEYSRC
    CHECK(!S(back, BltFast, blt_fast_fn, 63, 0, sprite, &half, 0)); // does not fit

    handle dc = 0;
    CHECK(S(back, GetSurfaceDC, get_dc_fn, &dc) || !dc);
    handle brush = CreateSolidBrush(0xffc0ff);
    const rect box = {36, 28, 52, 40};
    CHECK(!FillRect(dc, &box, brush));
    DeleteObject(brush);
    CHECK(S(back, ReleaseSurfaceDC, release_dc_fn, dc));
    const rect moved = {32, 24, 60, 46};
    CHECK(S(back, BltFast, blt_fast_fn, 36, 26, back, &moved, 0));

    CHECK(S(back, Lock, lock_fn, 0, &d, 0x10, 0));            // READONLY
    for (u32 y = 0; y < 48; ++y)
        for (u32 x = 0; x < 64; ++x) if (!same(((u32*)((char*)d.bits + y * d.pitch))[x] & 0xffffff, scene(x, y))) return 1;
    CHECK(S(back, Unlock, unlock_fn, 0));

    rect place;
    GetWindowRect(window, &place);
    CHECK(S(primary, Blt, blt_fn, &place, back, 0, 0x1000000, 0));
    dc = GetDC(window);
    for (u32 y = 0; y < 48; ++y)
        for (u32 x = 0; x < 64; ++x) if (!same(swap(GetPixel(dc, (int)x, (int)y)), scene(x, y))) return 1;
    ReleaseDC(window, dc);

    CHECK(DROP(sprite) || DROP(back) || DROP(primary) || DROP(clipper) || DROP(draw));
    DestroyWindow(window);
    return 0;
}

static u32 ramp(u32 i, u32 shift) { return i << 16 | (255 - i) << 8 | ((i + shift) & 255); }

static int full_screen(u32 bits) {
    handle window = CreateWindowExW(0, W("STATIC"), W("ddraw"), 0x90000000, 0, 0, 64, 48, 0, 0, GetModuleHandleW(0), 0);
    object *draw1 = 0, *draw = 0, *front = 0, *back = 0, *palette = 0;
    CHECK(DirectDrawCreate(0, (void**)&draw1, 0));
    CHECK(S(draw1, 0, query_fn, &draw2, &draw) || !draw);
    CHECK(DROP(draw1));
    CHECK(S(draw, SetCooperativeLevel, level_fn, window, 0x11)); // EXCLUSIVE | FULLSCREEN
    CHECK(S(draw, SetDisplayMode, mode2_fn, 640, 480, bits, 0, 0));
    surface_desc d;
    clear(&d, sizeof d);
    d.size = 120;
    d.flags = 0x21;                                           // CAPS | BACKBUFFERCOUNT
    d.format = (pixel_format){0};
    *(u32*)((char*)&d + 112) = 0x218;                         // PRIMARYSURFACE | FLIP | COMPLEX
    d.back_buffers = 1;
    CHECK(S(draw, CreateSurface, create_fn, &d, &front, 0));
    const u32 caps = 4;                                       // DDSCAPS_BACKBUFFER
    CHECK(S(front, GetAttachedSurface, attached_fn, &caps, &back) || !back);
    u32 colors[256];
    if (bits == 8) {
        for (u32 i = 0; i < 256; ++i) colors[i] = swap(ramp(i, 0));
        CHECK(S(draw, CreatePalette, create_palette_fn, 0x44, colors, &palette, 0)); // 8BIT | ALLOW256
        CHECK(S(front, SetPalette, set_object_fn, palette));
    }
    for (u32 frame = 0; frame < 2; ++frame) {
        clear(&d, sizeof d);
        d.size = 120;
        CHECK(S(back, Lock, lock_fn, 0, &d, 1, 0));
        CHECK(d.width != 640 || d.height != 480 || d.format.bits != bits || d.pitch < (int)(640 * bits / 8));
        for (u32 y = 0; y < 480; ++y)
            for (u32 x = 0; x < 640; ++x) {
                const u32 value = x * (frame + 1) + y;
                if (bits == 8) ((u8*)d.bits)[y * d.pitch + x] = (u8)value;
                else *(u16*)((u8*)d.bits + y * d.pitch + x * 2) = (u16)(value << 5 & 0xffe0);
            }
        CHECK(S(back, Unlock, unlock_fn, d.bits));
        CHECK(S(front, Flip, flip_fn, 0, 1));                 // DDFLIP_WAIT
        if (bits == 8 && frame) {
            // Palette animation shows without touching a pixel.
            for (u32 i = 0; i < 256; ++i) colors[i] = swap(ramp(i, 77));
            CHECK(S(palette, 6, entries_fn, 0, 0, 256, colors));
        }
        handle dc = GetDC(window);
        for (u32 y = 0; y < 480; y += 13)
            for (u32 x = 0; x < 640; x += 17) {
                const u32 value = x * (frame + 1) + y, shown = swap(GetPixel(dc, (int)x, (int)y));
                if (bits == 8) {
                    if (!same(shown, ramp(value & 255, frame ? 77 : 0))) return 1;
                } else {
                    const u32 r = value >> 6 & 31, g = value & 63;
                    if (!same(shown, (r << 3 | r >> 2) << 16 | (g << 2 | g >> 4) << 8)) return 1;
                }
            }
        ReleaseDC(window, dc);
    }
    // A mode change loses the surfaces; they come back only in their own mode.
    CHECK(S(draw, SetDisplayMode, mode2_fn, 800, 600, bits, 0, 0));
    CHECK(S(front, Flip, flip_fn, 0, 1) != 0x887601c2);       // DDERR_SURFACELOST
    CHECK(F(front, Restore, call0_fn)(front) != 0x8876024b);  // DDERR_WRONGMODE
    CHECK(S(draw, SetDisplayMode, mode2_fn, 640, 480, bits, 0, 0));
    CHECK(F(front, Restore, call0_fn)(front) || F(back, IsLost, call0_fn)(back));
    DROP(back);
    CHECK(DROP(front) || (palette && DROP(palette)) || DROP(draw));
    DestroyWindow(window);
    return 0;
}

u32 entry(void) {
    u32 drivers = 0;
    CHECK(DirectDrawEnumerateA(count_driver, &drivers) || !drivers);
    CHECK(in_a_window());
    CHECK(full_screen(8));
    CHECK(full_screen(16));
    CHECK(checked != 2 * 64 * 48 + 4 * 37 * 38);
    PRINT("DirectDraw verified 11768 pixels\n");
    return 0;
}
