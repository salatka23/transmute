#include "api.h"

// Direct3D 9 through the built-in d3d9.dll: fixed-function pretransformed
// geometry, a managed texture, shader-model 2 programs assembled here from
// the documented token format, depth testing, indexed drawing with a base
// vertex, readback through GetRenderTargetData and one Present. Vtable slots
// follow the published interface order; no SDK headers are used.
IMPORT void* Direct3DCreate9(u32);
IMPORT handle CreateWindowExW(u32, const u16*, const u16*, u32, int, int, int, int, handle, handle, handle, handle);
IMPORT int DestroyWindow(handle);

int _fltused;

typedef struct object { void** vtable; } object;
#define F(o, n, t) ((t)(o)->vtable[n])
typedef u32 (*release_fn)(object*);
#define DROP(o) F(o, 2, release_fn)(o)

typedef struct {
    u32 width, height, format, count, multisample, quality, swap_effect;
    handle window;
    int windowed, auto_depth;
    u32 depth_format, flags, refresh, interval;
} present_params;
typedef struct { int pitch; void* bits; } locked_rect;
typedef struct { u16 stream, offset; u8 type, method, usage, index; } element;
_Static_assert(sizeof(present_params) == 64 && sizeof(locked_rect) == 16 && sizeof(element) == 8, "Win64 layouts");

typedef u32 (*create_device_fn)(object*, u32, u32, handle, u32, present_params*, object**);
typedef u32 (*clear_fn)(object*, u32, const void*, u32, u32, float, u32);
typedef u32 (*scene_fn)(object*);
typedef u32 (*fvf_fn)(object*, u32);
typedef u32 (*draw_up_fn)(object*, u32, u32, const void*, u32);
typedef u32 (*create_texture_fn)(object*, u32, u32, u32, u32, u32, u32, object**, void*);
typedef u32 (*lock_level_fn)(object*, u32, locked_rect*, const void*, u32);
typedef u32 (*unlock_level_fn)(object*, u32);
typedef u32 (*set_texture_fn)(object*, u32, object*);
typedef u32 (*create_buffer_fn)(object*, u32, u32, u32, u32, object**, void*);
typedef u32 (*lock_buffer_fn)(object*, u32, u32, void**, u32);
typedef u32 (*unlock_fn)(object*);
typedef u32 (*create_declaration_fn)(object*, const element*, object**);
typedef u32 (*set_object_fn)(object*, object*);
typedef u32 (*create_shader_fn)(object*, const u32*, object**);
typedef u32 (*constants_fn)(object*, u32, const float*, u32);
typedef u32 (*stream_fn)(object*, u32, object*, u32, u32);
typedef u32 (*draw_indexed_fn)(object*, u32, int, u32, u32, u32, u32);
typedef u32 (*back_buffer_fn)(object*, u32, u32, u32, object**);
typedef u32 (*offscreen_fn)(object*, u32, u32, u32, u32, object**, void*);
typedef u32 (*copy_fn)(object*, object*, object*);
typedef u32 (*lock_rect_fn)(object*, locked_rect*, const void*, u32);
typedef u32 (*present_fn)(object*, const void*, const void*, handle, const void*);

enum {
    Present = 17, GetBackBuffer = 18, CreateTexture = 23, CreateVertexBuffer = 26, CreateIndexBuffer = 27,
    GetRenderTargetData = 32, CreateOffscreenPlainSurface = 36, BeginScene = 41, EndScene = 42, Clear = 43,
    SetTexture = 65, DrawIndexedPrimitive = 82, DrawPrimitiveUP = 83, CreateVertexDeclaration = 86,
    SetVertexDeclaration = 87, SetFVF = 89, CreateVertexShader = 91, SetVertexShader = 92,
    SetVertexShaderConstantF = 94, SetStreamSource = 100, SetIndices = 104, CreatePixelShader = 106,
    SetPixelShader = 107, SetPixelShaderConstantF = 109,
};

// Register tokens: type in bits 28-30 and 11-12, write mask or swizzle above.
#define REG(type, n) (0x80000000u | (((type) & 7u) << 28) | (((type) & 0x18u) << 8) | (n))
#define DST(type, n) (REG(type, n) | 0xf0000u)
#define SRC(type, n) (REG(type, n) | 0xe40000u)
enum { TEMP = 0, INPUT = 1, CONST = 2, TEXTURE = 3, RASTOUT = 4, ATTROUT = 5, TEXCRDOUT = 6, COLOROUT = 8, SAMPLER = 10 };

// vs_2_0: oPos = v0 * c0..c3, oD0 = v1.
static const u32 vs_color[] = {
    0xfffe0200,
    0x0200001f, 0x80000000, DST(INPUT, 0),
    0x0200001f, 0x8000000a, DST(INPUT, 1),
    0x03000014, DST(RASTOUT, 0), SRC(INPUT, 0), SRC(CONST, 0),
    0x02000001, DST(ATTROUT, 0), SRC(INPUT, 1),
    0x0000ffff,
};
// ps_2_0: oC0 = v0.
static const u32 ps_color[] = {
    0xffff0200,
    0x0200001f, 0x80000000, DST(INPUT, 0),
    0x02000001, DST(COLOROUT, 0), SRC(INPUT, 0),
    0x0000ffff,
};
// vs_2_0: oPos = v0, oT0 = v1.
static const u32 vs_texture[] = {
    0xfffe0200,
    0x0200001f, 0x80000000, DST(INPUT, 0),
    0x0200001f, 0x80000005, DST(INPUT, 1),
    0x02000001, DST(RASTOUT, 0), SRC(INPUT, 0),
    0x02000001, DST(TEXCRDOUT, 0), SRC(INPUT, 1),
    0x0000ffff,
};
// ps_2_0: oC0 = tex2D(s0, t0) * c0.
static const u32 ps_texture[] = {
    0xffff0200,
    0x0200001f, 0x80000000, REG(TEXTURE, 0) | 0x30000,
    0x0200001f, 0x90000000, DST(SAMPLER, 0),
    0x03000042, DST(TEMP, 0), SRC(TEXTURE, 0), SRC(SAMPLER, 0),
    0x03000005, DST(TEMP, 0), SRC(TEMP, 0), SRC(CONST, 0),
    0x02000001, DST(COLOROUT, 0), SRC(TEMP, 0),
    0x0000ffff,
};

static const u32 texels[4] = {0xff00ff00, 0xffffffff, 0xff000000, 0xffffff00};

static u32 expected(u32 x, u32 y) {
    if (y < 24) {
        if (x < 32) return 0xff0000;                        // fixed-function diffuse
        return texels[(y >= 12) * 2 + (x >= 48)] & 0xffffff; // fixed-function texture
    }
    if (x < 32) return 0xff00ff;                            // nearer quad passes the depth test
    return texels[(y >= 36) * 2 + (x >= 48)] & 0xffff00;     // texld times (1, 1, 0, 1)
}

static void put_hex(u32 value) {
    static const char digits[] = "0123456789abcdef";
    char text[8];
    for (int i = 0; i < 8; ++i) text[i] = digits[(value >> (28 - 4 * i)) & 15];
    print_text(text, 8);
}

static void put_number(u32 value) {
    char text[12];
    int n = 0;
    do text[11 - n++] = (char)('0' + value % 10); while (value /= 10);
    print_text(text + 12 - n, (u32)n);
}

#define CHECK(x) do { if (x) { PRINT("failed: " #x "\n"); return 1; } } while (0)

u32 entry(void) {
    object* d3d = (object*)Direct3DCreate9(32);
    CHECK(!d3d);
    handle window = CreateWindowExW(0, W("STATIC"), W("d3d9"), 0, 0, 0, 64, 48, 0, 0, GetModuleHandleW(0), 0);
    // X8R8G8B8 back buffer, DISCARD, windowed, automatic D24S8 depth.
    present_params pp = {64, 48, 22, 1, 0, 0, 1, window, 1, 1, 75, 0, 0, 0};
    object* device = 0;
    CHECK(F(d3d, 16, create_device_fn)(d3d, 0, 1, window, 0x40, &pp, &device) || !device);

    CHECK(F(device, Clear, clear_fn)(device, 0, 0, 3, 0xff0000ff, 1.0f, 0));
    CHECK(F(device, BeginScene, scene_fn)(device));

    // Pretransformed red quad (XYZRHW | DIFFUSE) over the top-left quarter.
    struct { float x, y, z, w; u32 color; } red[6] = {
        {-0.5f, -0.5f, 0.5f, 1, 0xffff0000}, {31.5f, -0.5f, 0.5f, 1, 0xffff0000}, {31.5f, 23.5f, 0.5f, 1, 0xffff0000},
        {-0.5f, -0.5f, 0.5f, 1, 0xffff0000}, {31.5f, 23.5f, 0.5f, 1, 0xffff0000}, {-0.5f, 23.5f, 0.5f, 1, 0xffff0000},
    };
    CHECK(F(device, SetFVF, fvf_fn)(device, 0x44));
    CHECK(F(device, DrawPrimitiveUP, draw_up_fn)(device, 4, 2, red, sizeof red[0]));

    // A managed 2x2 texture, modulated by the default white diffuse, drawn as
    // a pretransformed triangle fan over the top-right quarter.
    object* texture = 0;
    CHECK(F(device, CreateTexture, create_texture_fn)(device, 2, 2, 1, 0, 21, 1, &texture, 0) || !texture);
    locked_rect lr;
    CHECK(F(texture, 19, lock_level_fn)(texture, 0, &lr, 0, 0));
    for (u32 y = 0; y < 2; ++y)
        for (u32 x = 0; x < 2; ++x) ((u32*)((char*)lr.bits + y * lr.pitch))[x] = texels[y * 2 + x];
    CHECK(F(texture, 20, unlock_level_fn)(texture, 0));
    struct { float x, y, z, w, u, v; } fan[4] = {
        {31.5f, -0.5f, 0.5f, 1, 0, 0}, {63.5f, -0.5f, 0.5f, 1, 1, 0},
        {63.5f, 23.5f, 0.5f, 1, 1, 1}, {31.5f, 23.5f, 0.5f, 1, 0, 1},
    };
    CHECK(F(device, SetTexture, set_texture_fn)(device, 0, texture));
    CHECK(F(device, SetFVF, fvf_fn)(device, 0x104));
    CHECK(F(device, DrawPrimitiveUP, draw_up_fn)(device, 6, 2, fan, sizeof fan[0]));

    // Shader-model 2: two quads in one vertex buffer, drawn through one index
    // buffer with base vertices 0 and 4. The farther one must lose.
    static const element color_layout[] = {
        {0, 0, 3, 0, 0, 0}, {0, 16, 4, 0, 10, 0}, {0xff, 0, 17, 0, 0, 0},
    };
    static const element texture_layout[] = {
        {0, 0, 3, 0, 0, 0}, {0, 16, 1, 0, 5, 0}, {0xff, 0, 17, 0, 0, 0},
    };
    struct { float x, y, z, w; u32 color; } quads[8] = {
        {-1, 0, 0.25f, 1, 0xffff00ff}, {0, 0, 0.25f, 1, 0xffff00ff}, {0, -1, 0.25f, 1, 0xffff00ff}, {-1, -1, 0.25f, 1, 0xffff00ff},
        {-1, 0, 0.75f, 1, 0xff00ffff}, {0, 0, 0.75f, 1, 0xff00ffff}, {0, -1, 0.75f, 1, 0xff00ffff}, {-1, -1, 0.75f, 1, 0xff00ffff},
    };
    // Pixel centers sit on integer screen coordinates in Direct3D 9, so the
    // texture coordinates are moved a quarter texel off the texel edges.
    const float du = 1.0f / 64, dv = 1.0f / 48;
    struct { float x, y, z, w, u, v; } textured[4] = {
        {0, 0, 0.5f, 1, du, dv}, {1, 0, 0.5f, 1, 1 + du, dv}, {1, -1, 0.5f, 1, 1 + du, 1 + dv}, {0, -1, 0.5f, 1, du, 1 + dv},
    };
    static const u16 indices[6] = {0, 1, 2, 0, 2, 3};
    object *vb = 0, *tb = 0, *ib = 0, *color_decl = 0, *texture_decl = 0;
    object *vs1 = 0, *ps1 = 0, *vs2 = 0, *ps2 = 0;
    void* data;
    CHECK(F(device, CreateVertexBuffer, create_buffer_fn)(device, sizeof quads, 8, 0, 1, &vb, 0));
    CHECK(F(vb, 11, lock_buffer_fn)(vb, 0, 0, &data, 0));
    for (u32 i = 0; i < sizeof quads; ++i) ((char*)data)[i] = ((const char*)quads)[i];
    CHECK(F(vb, 12, unlock_fn)(vb));
    CHECK(F(device, CreateVertexBuffer, create_buffer_fn)(device, sizeof textured, 8, 0, 1, &tb, 0));
    CHECK(F(tb, 11, lock_buffer_fn)(tb, 0, 0, &data, 0));
    for (u32 i = 0; i < sizeof textured; ++i) ((char*)data)[i] = ((const char*)textured)[i];
    CHECK(F(tb, 12, unlock_fn)(tb));
    CHECK(F(device, CreateIndexBuffer, create_buffer_fn)(device, sizeof indices, 8, 101, 1, &ib, 0));
    CHECK(F(ib, 11, lock_buffer_fn)(ib, 0, sizeof indices, &data, 0));
    for (u32 i = 0; i < sizeof indices; ++i) ((char*)data)[i] = ((const char*)indices)[i];
    CHECK(F(ib, 12, unlock_fn)(ib));
    CHECK(F(device, CreateVertexDeclaration, create_declaration_fn)(device, color_layout, &color_decl));
    CHECK(F(device, CreateVertexDeclaration, create_declaration_fn)(device, texture_layout, &texture_decl));
    CHECK(F(device, CreateVertexShader, create_shader_fn)(device, vs_color, &vs1));
    CHECK(F(device, CreatePixelShader, create_shader_fn)(device, ps_color, &ps1));
    CHECK(F(device, CreateVertexShader, create_shader_fn)(device, vs_texture, &vs2));
    CHECK(F(device, CreatePixelShader, create_shader_fn)(device, ps_texture, &ps2));

    static const float identity[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    static const float mask[4] = {1, 1, 0, 1};
    CHECK(F(device, SetVertexDeclaration, set_object_fn)(device, color_decl));
    CHECK(F(device, SetVertexShader, set_object_fn)(device, vs1));
    CHECK(F(device, SetPixelShader, set_object_fn)(device, ps1));
    CHECK(F(device, SetVertexShaderConstantF, constants_fn)(device, 0, identity, 4));
    CHECK(F(device, SetStreamSource, stream_fn)(device, 0, vb, 0, sizeof quads[0]));
    CHECK(F(device, SetIndices, set_object_fn)(device, ib));
    CHECK(F(device, DrawIndexedPrimitive, draw_indexed_fn)(device, 4, 0, 0, 4, 0, 2));
    CHECK(F(device, DrawIndexedPrimitive, draw_indexed_fn)(device, 4, 4, 0, 4, 0, 2));

    CHECK(F(device, SetVertexDeclaration, set_object_fn)(device, texture_decl));
    CHECK(F(device, SetVertexShader, set_object_fn)(device, vs2));
    CHECK(F(device, SetPixelShader, set_object_fn)(device, ps2));
    CHECK(F(device, SetPixelShaderConstantF, constants_fn)(device, 0, mask, 1));
    CHECK(F(device, SetStreamSource, stream_fn)(device, 0, tb, 0, sizeof textured[0]));
    CHECK(F(device, DrawIndexedPrimitive, draw_indexed_fn)(device, 4, 0, 0, 4, 0, 2));
    CHECK(F(device, EndScene, scene_fn)(device));

    // Read the back buffer into system memory and compare every pixel.
    object *back = 0, *copy = 0;
    CHECK(F(device, GetBackBuffer, back_buffer_fn)(device, 0, 0, 0, &back));
    CHECK(F(device, CreateOffscreenPlainSurface, offscreen_fn)(device, 64, 48, 22, 2, &copy, 0));
    CHECK(F(device, GetRenderTargetData, copy_fn)(device, back, copy));
    CHECK(F(copy, 13, lock_rect_fn)(copy, &lr, 0, 0x10));
    u32 matched = 0, reported = 0;
    for (u32 y = 0; y < 48; ++y)
        for (u32 x = 0; x < 64; ++x) {
            const u32 pixel = ((const u32*)((const char*)lr.bits + y * lr.pitch))[x] & 0xffffff;
            if (pixel == expected(x, y)) ++matched;
            else if (reported++ < 4) {
                PRINT("mismatch at ");
                put_number(x);
                PRINT(",");
                put_number(y);
                PRINT(" got ");
                put_hex(pixel);
                PRINT(" expected ");
                put_hex(expected(x, y));
                PRINT("\n");
            }
        }
    CHECK(F(copy, 14, unlock_fn)(copy));
    CHECK(F(device, Present, present_fn)(device, 0, 0, 0, 0));

    // Unbind everything the device holds, then every reference must drop to zero.
    CHECK(F(device, SetTexture, set_texture_fn)(device, 0, 0));
    CHECK(F(device, SetStreamSource, stream_fn)(device, 0, 0, 0, 0));
    CHECK(F(device, SetIndices, set_object_fn)(device, 0));
    CHECK(F(device, SetVertexShader, set_object_fn)(device, 0));
    CHECK(F(device, SetPixelShader, set_object_fn)(device, 0));
    CHECK(F(device, SetVertexDeclaration, set_object_fn)(device, 0));
    DROP(back); // counted by its swap chain
    object* owned[] = {copy, texture, vb, tb, ib, color_decl, texture_decl, vs1, ps1, vs2, ps2};
    for (u32 i = 0; i < sizeof owned / sizeof owned[0]; ++i) CHECK(DROP(owned[i]));
    CHECK(DROP(device));
    CHECK(DROP(d3d));
    DestroyWindow(window);
    CHECK(matched != 64 * 48);
    PRINT("D3D9 verified 3072 pixels\n");
    return 0;
}
