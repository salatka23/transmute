#include "api.h"

// Drives the unmodified SDL 2 release DLL (scripts/win64/fetch-sdl2.sh)
// with its "direct3d" renderer, which is SDL's Direct3D 9 backend, and
// reads the frame back through SDL. The DLL is found next to this program.
// Functions are declared from SDL's public API documentation.
typedef struct { int x, y, w, h; } sdl_rect;
typedef struct {
    const char* name;
    u32 flags, formats;
    u32 format[16];
    int max_width, max_height;
} sdl_renderer_info;

typedef int (*init_fn)(u32);
typedef int (*hint_fn)(const char*, const char*);
typedef void* (*window_fn)(const char*, int, int, int, int, u32);
typedef void* (*renderer_fn)(void*, int, u32);
typedef int (*info_fn)(void*, sdl_renderer_info*);
typedef int (*color_fn)(void*, u8, u8, u8, u8);
typedef int (*renderer_op_fn)(void*);
typedef int (*blend_fn)(void*, int);
typedef int (*fill_fn)(void*, const sdl_rect*);
typedef void* (*texture_fn)(void*, u32, int, int, int);
typedef int (*update_fn)(void*, const sdl_rect*, const void*, int);
typedef int (*copy_fn)(void*, void*, const sdl_rect*, const sdl_rect*);
typedef int (*read_fn)(void*, const sdl_rect*, u32, void*, int);
typedef void (*destroy_fn)(void*);
typedef void (*quit_fn)(void);
typedef const char* (*error_fn)(void);

static handle sdl;
static void* get(const char* name) {
    void* p = GetProcAddress(sdl, name);
    if (!p) {
        PRINT("missing SDL export\n");
        ExitProcess(2);
    }
    return p;
}

static void print_string(const char* s) {
    u32 n = 0;
    while (s[n]) ++n;
    print_text(s, n);
}

static void put_hex(u32 value) {
    static const char digits[] = "0123456789abcdef";
    char text[8];
    for (int i = 0; i < 8; ++i) text[i] = digits[(value >> (28 - 4 * i)) & 15];
    print_text(text, 8);
}

static int near(u32 a, u32 b) {
    for (int shift = 0; shift < 32; shift += 8) {
        const int d = (int)((a >> shift) & 255) - (int)((b >> shift) & 255);
        if (d > 2 || d < -2) return 0;
    }
    return 1;
}

#define FAIL(text) do { PRINT(text); print_string(((error_fn)get("SDL_GetError"))()); PRINT("\n"); return 1; } while (0)

static u32 frame[64 * 48];

static u32 expected(u32 x, u32 y) {
    static const u32 texels[4] = {0xffffffff, 0xff000000, 0xffffff00, 0xff00ffff};
    if (x >= 8 && x < 24 && y >= 8 && y < 24) return 0xff00ff00;       // opaque fill
    if (x >= 32 && x < 48 && y >= 8 && y < 24) return 0xff7f0080;      // blue at alpha 128 over red
    if (x >= 8 && x < 24 && y >= 28 && y < 44) return texels[(y >= 36) * 2 + (x >= 16)];
    return 0xffff0000;                                                // clear
}

u32 entry(void) {
    sdl = LoadLibraryW(W("SDL2.dll"));
    if (!sdl) {
        PRINT("SDL2.dll not found\n");
        return 77;
    }
    ((hint_fn)get("SDL_SetHint"))("SDL_RENDER_DRIVER", "direct3d");
    if (((init_fn)get("SDL_Init"))(0x20)) FAIL("SDL_Init: ");
    void* window = ((window_fn)get("SDL_CreateWindow"))("d3d9", 0, 0, 64, 48, 0x8);
    if (!window) FAIL("SDL_CreateWindow: ");
    void* renderer = ((renderer_fn)get("SDL_CreateRenderer"))(window, -1, 0x2);
    if (!renderer) FAIL("SDL_CreateRenderer: ");
    sdl_renderer_info info;
    if (((info_fn)get("SDL_GetRendererInfo"))(renderer, &info)) FAIL("SDL_GetRendererInfo: ");
    const char* name = info.name;
    if (!(name[0] == 'd' && name[1] == 'i' && name[2] == 'r' && name[8] == 0)) {
        PRINT("renderer is ");
        print_string(name);
        PRINT("\n");
        return 1;
    }

    color_fn color = (color_fn)get("SDL_SetRenderDrawColor");
    fill_fn fill = (fill_fn)get("SDL_RenderFillRect");
    color(renderer, 255, 0, 0, 255);
    if (((renderer_op_fn)get("SDL_RenderClear"))(renderer)) FAIL("SDL_RenderClear: ");
    color(renderer, 0, 255, 0, 255);
    const sdl_rect opaque = {8, 8, 16, 16}, blended = {32, 8, 16, 16}, copied = {8, 28, 16, 16};
    if (fill(renderer, &opaque)) FAIL("SDL_RenderFillRect: ");
    ((blend_fn)get("SDL_SetRenderDrawBlendMode"))(renderer, 1);
    color(renderer, 0, 0, 255, 128);
    if (fill(renderer, &blended)) FAIL("SDL_RenderFillRect: ");

    // A 2x2 ARGB8888 texture scaled to 16x16 with nearest sampling.
    static const u32 texels[4] = {0xffffffff, 0xff000000, 0xffffff00, 0xff00ffff};
    void* texture = ((texture_fn)get("SDL_CreateTexture"))(renderer, 0x16362004, 0, 2, 2);
    if (!texture) FAIL("SDL_CreateTexture: ");
    if (((update_fn)get("SDL_UpdateTexture"))(texture, 0, texels, 8)) FAIL("SDL_UpdateTexture: ");
    if (((copy_fn)get("SDL_RenderCopy"))(renderer, texture, 0, &copied)) FAIL("SDL_RenderCopy: ");

    // The output may be larger than requested if the window gained a frame.
    const sdl_rect area = {0, 0, 64, 48};
    if (((read_fn)get("SDL_RenderReadPixels"))(renderer, &area, 0x16362004, frame, 64 * 4)) FAIL("SDL_RenderReadPixels: ");
    u32 matched = 0, reported = 0;
    for (u32 y = 0; y < 48; ++y)
        for (u32 x = 0; x < 64; ++x) {
            if (near(frame[y * 64 + x], expected(x, y))) ++matched;
            else if (reported++ < 4) {
                PRINT("pixel ");
                put_hex(y * 64 + x);
                PRINT(" is ");
                put_hex(frame[y * 64 + x]);
                PRINT(" not ");
                put_hex(expected(x, y));
                PRINT("\n");
            }
        }
    ((renderer_op_fn)get("SDL_RenderPresent"))(renderer);
    ((destroy_fn)get("SDL_DestroyTexture"))(texture);
    ((destroy_fn)get("SDL_DestroyRenderer"))(renderer);
    ((destroy_fn)get("SDL_DestroyWindow"))(window);
    ((quit_fn)get("SDL_Quit"))();
    if (matched != 64 * 48) return 1;
    PRINT("SDL2 direct3d renderer verified 3072 pixels\n");
    return 0;
}
