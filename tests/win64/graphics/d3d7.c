#include "api.h"

// Direct3D 7 on DirectDraw surfaces, as programs of its time used it: color
// keyed and palettized textures, a depth buffer that Blt fills, lights,
// ProcessVertices, and blits into a render target between two draws. Every
// pixel is checked in the render target and again in the window. Vtable
// slots follow the published interfaces; no SDK headers are used.
typedef struct { u32 a; u16 b, c; u8 d[8]; } guid;
IMPORT u32 DirectDrawCreateEx(const guid*, void**, const guid*, void*);
IMPORT handle CreateWindowExW(u32, const u16*, const u16*, u32, int, int, int, int, handle, handle, handle, handle);
IMPORT int DestroyWindow(handle);
IMPORT int GetWindowRect(handle, void*);
IMPORT handle GetDC(handle);
IMPORT int ReleaseDC(handle, handle);
IMPORT u32 GetPixel(handle, int, int);

int _fltused;

typedef struct object { void** vtable; } object;
#define DROP(o) ((u32 (*)(object*))(o)->vtable[2])(o)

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
} surface_desc;
typedef struct { u32 size, words[25], fill, rest[5]; } blt_fx;
typedef struct { u32 type; float diffuse[4], specular[4], ambient[4], position[3], direction[3], range, falloff, attenuation[3], theta, phi; } light7;
typedef struct { float diffuse[4], ambient[4], specular[4], emissive[4], power; } material7;
typedef struct { u32 x, y, width, height; float near_z, far_z; } viewport7;
typedef struct { float x, y, z, w; u32 color; float u, v; } screen_vertex; // XYZRHW | DIFFUSE | TEX1
typedef struct { float x, y, z, nx, ny, nz; } lit_vertex;
typedef struct { float x, y, z; u32 color; } plain_vertex;
_Static_assert(sizeof(light7) == 104 && sizeof(material7) == 68, "published layouts");

typedef u32 (*query_fn)(object*, const guid*, object**);
typedef u32 (*create_fn)(object*, void*, object**, void*);
typedef u32 (*create_clipper_fn)(object*, u32, object**, void*);
typedef u32 (*create_palette_fn)(object*, u32, const u32*, object**, void*);
typedef u32 (*level_fn)(object*, handle, u32);
typedef u32 (*set_window_fn)(object*, u32, handle);
typedef u32 (*set_object_fn)(object*, object*);
typedef u32 (*lock_fn)(object*, const rect*, surface_desc*, u32, handle);
typedef u32 (*unlock_fn)(object*, void*);
typedef u32 (*attached_fn)(object*, const u32*, object**);
typedef u32 (*blt_fn)(object*, const rect*, object*, const rect*, u32, const blt_fx*);
typedef u32 (*key_fn)(object*, u32, const u32*);
typedef u32 (*enum_fn)(object*, u32 (*)(char*, char*, void*, void*), void*);
typedef u32 (*device_fn)(object*, const guid*, object*, object**);
typedef u32 (*buffer_fn)(object*, const u32*, object**, u32);
typedef u32 (*map_fn)(object*, u32, void**, u32*);
typedef u32 (*process_fn)(object*, u32, u32, u32, object*, u32, object*, u32);
typedef u32 (*clear_fn)(object*, u32, const rect*, u32, u32, float, u32);
typedef u32 (*state_fn)(object*, u32, u32);
typedef u32 (*stage_fn)(object*, u32, u32, u32);
typedef u32 (*pointer_fn)(object*, const void*);
typedef u32 (*indexed_fn)(object*, u32, const void*);
typedef u32 (*texture_fn)(object*, u32, object*);
typedef u32 (*draw_fn)(object*, u32, u32, const void*, u32, u32);
typedef u32 (*draw_buffer_fn)(object*, u32, object*, u32, u32, u32);

enum {
    CreateClipper = 4, CreatePalette = 5, CreateSurface = 6, SetCooperativeLevel = 20,
    AddAttachedSurface = 3, Blt = 5, GetAttachedSurface = 12, Lock = 25, SetClipper = 28, SetColorKey = 29, SetPalette = 31, Unlock = 32,
    EnumDevices = 3, CreateDevice = 4, CreateVertexBuffer = 5,
    BeginScene = 5, EndScene = 6, Clear = 10, SetTransform = 11, SetViewport = 13, SetMaterial = 16, SetLight = 18,
    SetRenderState = 20, DrawPrimitive = 25, DrawPrimitiveVB = 31, SetTexture = 35, SetTextureStageState = 37, LightEnable = 44,
    LockBuffer = 3, UnlockBuffer = 4, ProcessVertices = 5,
};

static const guid draw7 = {0x15e65ec0, 0x3b9c, 0x11d2, {0xb9, 0x2f, 0x00, 0x60, 0x97, 0x97, 0xea, 0x5b}};
static const guid direct3d7 = {0xf5049e77, 0x4861, 0x11d2, {0xa4, 0x07, 0x00, 0xa0, 0xc9, 0x06, 0x29, 0xa8}};
static const guid hal = {0x84e63de0, 0x46aa, 0x11cf, {0x81, 0x6f, 0x00, 0x00, 0xc0, 0x20, 0x15, 0x6e}};

#define CHECK(x) do { if (x) { PRINT("failed: " #x "\n"); return 1; } } while (0)
#define S(o, slot, type, ...) ((type)(o)->vtable[slot])(o, __VA_ARGS__)
#define N(o, slot) ((u32 (*)(object*))(o)->vtable[slot])(o)

static void* clear(void* p, u32 size) {
    for (u32 i = 0; i < size; ++i) ((volatile char*)p)[i] = 0;
    return p;
}

static u32 checked;
// Blending rounds; everything else would also pass an exact comparison.
static int near(u32 got, u32 want, u32 x, u32 y) {
    int good = 1;
    for (int shift = 0; shift < 24; shift += 8) {
        const int d = (int)(got >> shift & 255) - (int)(want >> shift & 255);
        good &= d >= -1 && d <= 1;
    }
    if (good) { ++checked; return 1; }
    static const char digits[] = "0123456789abcdef";
    const u32 all[4] = {x, y, got, want};
    char text[36];
    for (int i = 0; i < 36; ++i) text[i] = i % 9 == 8 ? ' ' : digits[(all[i / 9] >> (28 - 4 * (i % 9))) & 15];
    text[35] = '\n';
    print_text(text, 36);
    return 0;
}

enum { Width = 96, Height = 64, Background = 0x204060 };

static u32 blend(u32 color) {
    u32 out = 0;
    for (int shift = 0; shift < 24; shift += 8)
        out |= ((color >> shift & 255) * 128 + (Background >> shift & 255) * 127 + 127) / 255 << shift;
    return out;
}

static const u32 colors[4] = {0xff0000, 0x00ff00, 0xffffff, 0x000000};

static u32 scene(u32 x, u32 y) {
    if (y < 32) {
        // Every second texel has the key color.
        if (x < 32) return (x / 8 + y / 8) & 1 ? 0x0000ff : Background;
        if (x < 64) return blend(colors[y / 16 * 2 + (x - 32) / 16]);
        // Near in the left half, and filled nearer still in one corner.
        return x < 80 ? 0x0000ff : y < 16 ? 0xff0000 : Background;
    }
    if (x < 32) return 0x00ff33;
    if (x < 64) return x >= 40 && x < 56 && y >= 40 && y < 56 ? 0xffc000 : Background;
    if (x >= 88 && y >= 40 && y < 48) return x < 92 ? 0xffffff : 0x00ffff;
    return Background;
}

static u32 count_device(char* text, char* name, void* caps, void* context) {
    if (text[0] && name[0] && caps) ++*(u32*)context;
    return 1;
}

static u32 quad(object* device, int left, int top, int right, int bottom, float z, u32 color) {
    const float x0 = (float)left - 0.5f, y0 = (float)top - 0.5f, x1 = (float)right - 0.5f, y1 = (float)bottom - 0.5f;
    const screen_vertex v[4] = {
        {x0, y0, z, 1, color, 0, 0}, {x1, y0, z, 1, color, 1, 0}, {x0, y1, z, 1, color, 0, 1}, {x1, y1, z, 1, color, 1, 1},
    };
    return S(device, DrawPrimitive, draw_fn, 5, 0x144, v, 4, 0);
}

// Writes a whole mip chain through its first level, then shows each level in
// a strip below the scene.
static int mip_chain(object* draw, object* device, object* target) {
    object* chain = 0;
    surface_desc d;
    clear(&d, sizeof d);
    d.size = sizeof d;
    d.flags = 0x1007;                                         // CAPS | HEIGHT | WIDTH | PIXELFORMAT
    d.width = d.height = 8;
    d.format = (pixel_format){32, 0x40, 0, 32, 0xff0000, 0xff00, 0xff, 0};
    d.caps = 0x401008;                                        // TEXTURE | MIPMAP | COMPLEX
    d.caps2 = 0x10;                                           // TEXTUREMANAGE
    CHECK(S(draw, CreateSurface, create_fn, &d, &chain, 0));
    CHECK(S(chain, Lock, lock_fn, 0, &d, 1, 0));
    u32 *texel = d.bits, *first = texel;
    for (u32 l = 0; l < 4; ++l)
        for (u32 i = 64 >> 2 * l; i--;) *texel++ = 0x111111 * (l + 1);
    CHECK(S(chain, Unlock, unlock_fn, 0));
    object* level = chain;
    for (u32 l = 0; l < 4; first += 64 >> 2 * l, ++l) {
        CHECK(S(level, Lock, lock_fn, 0, &d, 0x10, 0));
        CHECK(d.bits != first || *first != 0x111111 * (l + 1));
        CHECK(S(level, Unlock, unlock_fn, 0));
        const u32 lower[4] = {0x401000, 0, 0, 0};
        object* next = 0;
        CHECK((S(level, GetAttachedSurface, attached_fn, lower, &next) != 0) != (l == 3));
        if (level != chain) DROP(level);
        level = next;
    }
    CHECK(S(device, SetTexture, texture_fn, 0, chain));
    CHECK(S(device, SetTextureStageState, stage_fn, 0, 18, 2)); // MIPFILTER, point
    CHECK(N(device, BeginScene));
    for (u32 l = 0; l < 4; ++l) {
        CHECK(S(device, SetTextureStageState, stage_fn, 0, 20, l)); // MAXMIPLEVEL
        CHECK(quad(device, (int)l * 8 + 64, 52, (int)l * 8 + 72, 60, 0, 0xffffffff));
    }
    CHECK(N(device, EndScene));
    CHECK(S(device, SetTexture, texture_fn, 0, 0));
    clear(&d, sizeof d);
    d.size = sizeof d;
    CHECK(S(target, Lock, lock_fn, 0, &d, 0x10, 0));
    for (u32 l = 0; l < 4; ++l) if (!near(((u32*)((char*)d.bits + 53 * d.pitch))[68 + 8 * l], 0x111111 * (l + 1), l, 0)) return 1;
    CHECK(S(target, Unlock, unlock_fn, 0));
    // Leave the scene as it was.
    CHECK(quad(device, 64, 52, 96, 60, 0, 0xff000000 | Background));
    CHECK(DROP(chain));
    return 0;
}

static int render(void) {
    handle window = CreateWindowExW(0, W("STATIC"), W("d3d7"), 0x90000000, 100, 80, Width, Height, 0, 0, GetModuleHandleW(0), 0);
    object *draw = 0, *d3d = 0, *primary = 0, *clipper = 0, *target = 0, *depth = 0, *sprite = 0, *tiles = 0, *palette = 0;
    object *device = 0, *from = 0, *to = 0;
    CHECK(DirectDrawCreateEx(0, (void**)&draw, &draw7, 0) || !draw);
    CHECK(S(draw, SetCooperativeLevel, level_fn, window, 8)); // DDSCL_NORMAL
    CHECK(S(draw, 0, query_fn, &direct3d7, &d3d) || !d3d);
    u32 devices = 0;
    CHECK(S(d3d, EnumDevices, enum_fn, count_device, &devices) || devices < 2);

    surface_desc d;
    clear(&d, sizeof d);
    d.size = sizeof d;
    d.flags = 1;
    d.caps = 0x200;                                           // PRIMARYSURFACE
    CHECK(S(draw, CreateSurface, create_fn, &d, &primary, 0));
    CHECK(S(draw, CreateClipper, create_clipper_fn, 0, &clipper, 0));
    CHECK(S(clipper, 8, set_window_fn, 0, window));
    CHECK(S(primary, SetClipper, set_object_fn, clipper));

    d.flags = 0x1007;                                         // CAPS | HEIGHT | WIDTH | PIXELFORMAT
    d.width = Width;
    d.height = Height;
    d.format = (pixel_format){32, 0x40, 0, 32, 0xff0000, 0xff00, 0xff, 0};
    d.caps = 0x2040;                                          // OFFSCREENPLAIN | 3DDEVICE
    CHECK(S(draw, CreateSurface, create_fn, &d, &target, 0));
    d.format = (pixel_format){32, 0x400, 0, 16, 0, 0xffff, 0, 0};
    d.caps = 0x20000;                                         // ZBUFFER
    CHECK(S(draw, CreateSurface, create_fn, &d, &depth, 0));
    CHECK(S(target, AddAttachedSurface, set_object_fn, depth));
    d.width = d.height = 4;
    d.format = (pixel_format){32, 0x40, 0, 16, 0xf800, 0x7e0, 0x1f, 0};
    d.caps = 0x1000;                                          // TEXTURE
    CHECK(S(draw, CreateSurface, create_fn, &d, &sprite, 0));
    d.width = d.height = 2;
    d.format = (pixel_format){32, 0x60, 0, 8, 0, 0, 0, 0};    // RGB | PALETTEINDEXED8
    CHECK(S(draw, CreateSurface, create_fn, &d, &tiles, 0));

    CHECK(S(sprite, Lock, lock_fn, 0, &d, 1, 0));
    for (u32 i = 0; i < 16; ++i) *(u16*)((u8*)d.bits + i / 4 * d.pitch + i % 4 * 2) = (i / 4 + i % 4) & 1 ? 0x001f : 0xf81f;
    CHECK(S(sprite, Unlock, unlock_fn, 0));
    const u32 key[2] = {0xf81f, 0xf81f};
    CHECK(S(sprite, SetColorKey, key_fn, 8, key));            // DDCKEY_SRCBLT
    CHECK(S(tiles, Lock, lock_fn, 0, &d, 1, 0));
    for (u32 i = 0; i < 4; ++i) *((u8*)d.bits + i / 2 * d.pitch + i % 2) = (u8)(i + 10);
    CHECK(S(tiles, Unlock, unlock_fn, 0));
    u32 entries[256];
    clear(entries, sizeof entries);
    for (u32 i = 0; i < 4; ++i) entries[i + 10] = (colors[i] & 255) << 16 | (colors[i] & 0xff00) | colors[i] >> 16;
    CHECK(S(draw, CreatePalette, create_palette_fn, 0x44, entries, &palette, 0));
    CHECK(S(tiles, SetPalette, set_object_fn, palette));

    CHECK(S(d3d, CreateDevice, device_fn, &hal, target, &device) || !device);
    CHECK(S(device, SetRenderState, state_fn, 22, 1));        // CULLMODE, none
    CHECK(S(device, Clear, clear_fn, 0, 0, 3, 0xff000000 | Background, 1, 0));
    CHECK(N(device, BeginScene));
    CHECK(S(device, SetTexture, texture_fn, 0, sprite));
    CHECK(S(device, SetRenderState, state_fn, 41, 1));        // COLORKEYENABLE
    CHECK(quad(device, 0, 0, 32, 32, 0, 0xffffffff));
    CHECK(S(device, SetTexture, texture_fn, 0, tiles));
    CHECK(S(device, SetTextureStageState, stage_fn, 0, 5, 0)); // ALPHAARG1, diffuse
    CHECK(S(device, SetRenderState, state_fn, 27, 1));        // ALPHABLENDENABLE
    CHECK(S(device, SetRenderState, state_fn, 19, 5));        // SRCALPHA
    CHECK(S(device, SetRenderState, state_fn, 20, 6));        // INVSRCALPHA
    CHECK(quad(device, 32, 0, 64, 32, 0, 0x80ffffff));
    CHECK(S(device, SetRenderState, state_fn, 27, 0));
    CHECK(S(device, SetTexture, texture_fn, 0, 0));

    CHECK(quad(device, 64, 0, 80, 32, 0.25f, 0xff0000ff));
    blt_fx fx;
    clear(&fx, sizeof fx);
    fx.size = sizeof fx;
    fx.fill = 0x2000;
    const rect corner = {80, 16, 96, 32}, patch = {88, 40, 96, 48};
    CHECK(S(depth, Blt, blt_fn, &corner, 0, 0, 0x3000000, &fx)); // WAIT | DEPTHFILL
    CHECK(quad(device, 64, 0, 96, 32, 0.5f, 0xffff0000));

    // A light along z on a quad that faces it, in its own viewport.
    viewport7 view = {0, 32, 32, 32, 0, 1};
    CHECK(S(device, SetViewport, pointer_fn, &view));
    light7 light;
    material7 material;
    clear(&light, sizeof light);
    clear(&material, sizeof material);
    light.type = 3;
    light.diffuse[0] = light.diffuse[1] = light.diffuse[2] = light.direction[2] = 1;
    material.diffuse[1] = material.diffuse[3] = 1;
    material.diffuse[2] = 0.2f;
    CHECK(S(device, SetLight, indexed_fn, 0, &light));
    CHECK(S(device, LightEnable, state_fn, 0, 1));
    CHECK(S(device, SetMaterial, pointer_fn, &material));
    const lit_vertex lit[4] = {{-1, 1, 0, 0, 0, -1}, {1, 1, 0, 0, 0, -1}, {-1, -1, 0, 0, 0, -1}, {1, -1, 0, 0, 0, -1}};
    CHECK(S(device, DrawPrimitive, draw_fn, 5, 0x12, lit, 4, 0));

    // Half size through the CPU's vertex processing.
    view.x = 32;
    CHECK(S(device, SetViewport, pointer_fn, &view));
    const float half[16] = {0.5f, 0, 0, 0, 0, 0.5f, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    CHECK(S(device, SetTransform, indexed_fn, 1, half));
    u32 buffer[4] = {16, 0, 0x42, 4};
    CHECK(S(d3d, CreateVertexBuffer, buffer_fn, buffer, &from, 0));
    buffer[2] = 0x44;
    CHECK(S(d3d, CreateVertexBuffer, buffer_fn, buffer, &to, 0));
    plain_vertex* v = 0;
    CHECK(S(from, LockBuffer, map_fn, 0, (void**)&v, 0) || !v);
    for (int i = 0; i < 4; ++i) {
        v[i].x = i & 1 ? 1.0f : -1.0f;
        v[i].y = i & 2 ? -1.0f : 1.0f;
        v[i].z = 0;
        v[i].color = 0xffffc000;
    }
    CHECK(N(from, UnlockBuffer));
    CHECK(S(to, ProcessVertices, process_fn, 1, 0, 4, from, 0, device, 0)); // D3DVOP_TRANSFORM
    CHECK(S(device, DrawPrimitiveVB, draw_buffer_fn, 5, to, 0, 4, 0));

    // A blit over what was drawn, and a draw over what was blitted.
    fx.fill = 0xffffff;
    CHECK(S(target, Blt, blt_fn, &patch, 0, 0, 0x1000400, &fx));
    view = (viewport7){0, 0, Width, Height, 0, 1};
    CHECK(S(device, SetViewport, pointer_fn, &view));
    CHECK(quad(device, 92, 40, 96, 48, 0, 0xff00ffff));
    CHECK(N(device, EndScene));

    clear(&d, sizeof d);
    d.size = sizeof d;
    CHECK(S(target, Lock, lock_fn, 0, &d, 0x10, 0));          // READONLY
    for (u32 y = 0; y < Height; ++y)
        for (u32 x = 0; x < Width; ++x) if (!near(((u32*)((char*)d.bits + y * d.pitch))[x], scene(x, y), x, y)) return 1;
    CHECK(S(target, Unlock, unlock_fn, 0));
    CHECK(S(depth, Lock, lock_fn, 0, &d, 0x10, 0));
    CHECK(((u16*)((char*)d.bits + 5 * d.pitch))[70] != 0x4000 || ((u16*)((char*)d.bits + 20 * d.pitch))[90] != 0x2000);
    CHECK(S(depth, Unlock, unlock_fn, 0));

    CHECK(mip_chain(draw, device, target));

    rect place;
    GetWindowRect(window, &place);
    CHECK(S(primary, Blt, blt_fn, &place, target, 0, 0x1000000, 0));
    handle dc = GetDC(window);
    for (u32 y = 0; y < Height; ++y)
        for (u32 x = 0; x < Width; ++x) {
            const u32 shown = GetPixel(dc, (int)x, (int)y);
            if (!near((shown & 255) << 16 | (shown & 0xff00) | (shown >> 16 & 255), scene(x, y), x, y)) return 1;
        }
    ReleaseDC(window, dc);

    CHECK(DROP(from) || DROP(to) || DROP(device) || DROP(tiles) || DROP(palette) || DROP(sprite) || DROP(target));
    CHECK(DROP(depth) || DROP(primary) || DROP(clipper));
    CHECK(DROP(d3d) != 1 || DROP(draw));
    DestroyWindow(window);
    return 0;
}

u32 entry(void) {
    CHECK(render());
    CHECK(checked != 2 * Width * Height + 4);
    PRINT("Direct3D 7 verified 12288 pixels\n");
    return 0;
}
