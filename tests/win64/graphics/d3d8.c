#include "api.h"

// Direct3D 8 through the built-in d3d8.dll: what differs from Direct3D 9 is
// used on purpose. Shaders and state blocks are numbers, the FVF code goes to
// SetVertexShader, the vertex declaration carries constants, SetIndices takes
// the base vertex, sampler states are texture stage states, and the frame is
// read back with CopyRects. Vtable slots and token formats follow the
// published interfaces; no SDK headers are used.
IMPORT void* Direct3DCreate8(u32);
IMPORT u32 ValidateVertexShader(const u32*, const u32*, const void*, int, char**);
IMPORT handle CreateWindowExW(u32, const u16*, const u16*, u32, int, int, int, int, handle, handle, handle, handle);
IMPORT int DestroyWindow(handle);

int _fltused;

typedef struct object { void** vtable; } object;
#define F(o, n, t) ((t)(o)->vtable[n])
typedef u32 (*release_fn)(object*);
#define DROP(o) F(o, 2, release_fn)(o)

typedef struct {
    u32 width, height, format, count, multisample, swap_effect;
    handle window;
    int windowed, auto_depth;
    u32 depth_format, flags, refresh, interval;
} present_params;
typedef struct { int pitch; void* bits; } locked_rect;
typedef struct { int left, top, right, bottom; } rect;
typedef struct { int x, y; } point;
_Static_assert(sizeof(present_params) == 56 && sizeof(locked_rect) == 16, "Win64 layouts");

typedef u32 (*create_device_fn)(object*, u32, u32, handle, u32, present_params*, object**);
typedef u32 (*clear_fn)(object*, u32, const void*, u32, u32, float, u32);
typedef u32 (*call0_fn)(object*);
typedef u32 (*call1_fn)(object*, u32);
typedef u32 (*call2_fn)(object*, u32, u32);
typedef u32 (*call3_fn)(object*, u32, u32, u32);
typedef u32 (*out_fn)(object*, u32*);
typedef u32 (*block_fn)(object*, u32, u32*);
typedef u32 (*draw_up_fn)(object*, u32, u32, const void*, u32);
typedef u32 (*create_texture_fn)(object*, u32, u32, u32, u32, u32, u32, object**);
typedef u32 (*lock_level_fn)(object*, u32, locked_rect*, const void*, u32);
typedef u32 (*set_texture_fn)(object*, u32, object*);
typedef u32 (*create_buffer_fn)(object*, u32, u32, u32, u32, object**);
typedef u32 (*lock_buffer_fn)(object*, u32, u32, void**, u32);
typedef u32 (*vertex_shader_fn)(object*, const u32*, const u32*, u32*, u32);
typedef u32 (*pixel_shader_fn)(object*, const u32*, u32*);
typedef u32 (*constants_fn)(object*, u32, const float*, u32);
typedef u32 (*stream_fn)(object*, u32, object*, u32);
typedef u32 (*indices_fn)(object*, object*, u32);
typedef u32 (*draw_indexed_fn)(object*, u32, u32, u32, u32, u32);
typedef u32 (*back_buffer_fn)(object*, u32, u32, object**);
typedef u32 (*image_fn)(object*, u32, u32, u32, object**);
typedef u32 (*copy_fn)(object*, object*, const rect*, u32, object*, const point*);
typedef u32 (*lock_rect_fn)(object*, locked_rect*, const void*, u32);
typedef u32 (*present_fn)(object*, const void*, const void*, handle, const void*);

enum {
    Present = 15, GetBackBuffer = 16, CreateTexture = 20, CreateVertexBuffer = 23, CreateIndexBuffer = 24,
    CreateImageSurface = 27, CopyRects = 28, BeginScene = 34, EndScene = 35, Clear = 36, SetRenderState = 50,
    GetRenderState = 51, BeginStateBlock = 52, EndStateBlock = 53, ApplyStateBlock = 54, DeleteStateBlock = 56,
    SetTexture = 61, SetTextureStageState = 63, DrawIndexedPrimitive = 71, DrawPrimitiveUP = 72,
    CreateVertexShader = 75, SetVertexShader = 76, GetVertexShader = 77, DeleteVertexShader = 78,
    SetStreamSource = 83, SetIndices = 85, CreatePixelShader = 87, SetPixelShader = 88, DeletePixelShader = 90,
    SetPixelShaderConstant = 91,
};

// D3DVSD_STREAM(0), four floats in v0, a color in v5, D3DVSD_END. The constant c4 is one half,
// moved by 1/128 so that no pixel center samples a texel edge.
static const u32 declaration[] = {
    0x20000000, 0x40030000, 0x40040005,
    0x82000004, 0x3f020000, 0x3efc0000, 0, 0,
    0xffffffff,
};
// vs_1_1: mov oPos, v0; mov oD0, v5; add oT0, v0, c4.
static const u32 vs_code[] = {
    0xfffe0101,
    0x00000001, 0xc00f0000, 0x90e40000,
    0x00000001, 0xd00f0000, 0x90e40005,
    0x00000002, 0xe00f0000, 0x90e40000, 0xa0e40004,
    0x0000ffff,
};
// ps_1_1: tex t0; mul r0, t0, c0.
static const u32 ps_code[] = {
    0xffff0101,
    0x00000042, 0xb00f0000,
    0x00000005, 0x800f0000, 0xb0e40000, 0xa0e40000,
    0x0000ffff,
};

static const u32 texels[4] = {0xff00ff00, 0xffffffff, 0xff000000, 0xffffff00};

static u32 expected(u32 x, u32 y) {
    if (y < 24) {
        if (x < 32) return 0xff0000;                         // blended with ONE, ZERO by the state block
        return texels[(y >= 12) * 2 + (x >= 48)] & 0xffffff;  // fixed-function texture
    }
    if (x < 32) return 0xff00ff;                             // nearer quad passes the depth test
    // oT0 is the position plus one half: u runs from 0.5 to 1.5 and v from
    // 0.5 to -0.5, so both wrap in the middle of the quad.
    return texels[(y >= 36) * 2 + (x < 48)] & 0xffff00;
}

static void put_hex(u32 value) {
    static const char digits[] = "0123456789abcdef";
    char text[8];
    for (int i = 0; i < 8; ++i) text[i] = digits[(value >> (28 - 4 * i)) & 15];
    print_text(text, 8);
}

#define CHECK(x) do { if (x) { PRINT("failed: " #x "\n"); return 1; } } while (0)
#define D(slot, type, ...) F(device, slot, type)(device, __VA_ARGS__)

u32 entry(void) {
    CHECK(ValidateVertexShader(vs_code, declaration, 0, 0, 0));
    object* d3d = (object*)Direct3DCreate8(220);
    CHECK(!d3d);
    handle window = CreateWindowExW(0, W("STATIC"), W("d3d8"), 0, 0, 0, 64, 48, 0, 0, GetModuleHandleW(0), 0);
    // X8R8G8B8 back buffer, DISCARD, windowed, automatic D24S8 depth.
    present_params pp = {64, 48, 22, 1, 0, 1, window, 1, 1, 75, 0, 0, 0};
    object* device = 0;
    CHECK(F(d3d, 15, create_device_fn)(d3d, 0, 1, window, 0x40, &pp, &device) || !device);

    CHECK(D(Clear, clear_fn, 0, 0, 3, 0xff0000ff, 1.0f, 0));
    CHECK(F(device, BeginScene, call0_fn)(device));

    // Recording does not touch the device; applying the block does.
    u32 block = 0, value = 0;
    CHECK(F(device, BeginStateBlock, call0_fn)(device));
    CHECK(D(SetRenderState, call2_fn, 27, 1));               // ALPHABLENDENABLE
    CHECK(D(SetRenderState, call2_fn, 19, 2));               // SRCBLEND ONE
    CHECK(D(SetRenderState, call2_fn, 20, 1));               // DESTBLEND ZERO
    CHECK(D(EndStateBlock, out_fn, &block) || !block);
    CHECK(D(GetRenderState, block_fn, 27, &value) || value);
    CHECK(D(ApplyStateBlock, call1_fn, block));
    CHECK(D(GetRenderState, block_fn, 27, &value) || !value);
    CHECK(D(DeleteStateBlock, call1_fn, block));

    struct { float x, y, z, w; u32 color; } red[4] = {
        {-0.5f, -0.5f, 0.5f, 1, 0x80ff0000}, {31.5f, -0.5f, 0.5f, 1, 0x80ff0000},
        {31.5f, 23.5f, 0.5f, 1, 0x80ff0000}, {-0.5f, 23.5f, 0.5f, 1, 0x80ff0000},
    };
    CHECK(D(SetVertexShader, call1_fn, 0x44));               // an FVF code: XYZRHW | DIFFUSE
    CHECK(D(DrawPrimitiveUP, draw_up_fn, 6, 2, red, sizeof red[0]));

    object* texture = 0;
    CHECK(D(CreateTexture, create_texture_fn, 2, 2, 1, 0, 21, 1, &texture) || !texture);
    locked_rect lr;
    CHECK(F(texture, 16, lock_level_fn)(texture, 0, &lr, 0, 0));
    for (u32 y = 0; y < 2; ++y)
        for (u32 x = 0; x < 2; ++x) ((u32*)((char*)lr.bits + y * lr.pitch))[x] = texels[y * 2 + x];
    CHECK(F(texture, 17, call1_fn)(texture, 0));
    struct { float x, y, z, w, u, v; } fan[4] = {
        {31.5f, -0.5f, 0.5f, 1, 0, 0}, {63.5f, -0.5f, 0.5f, 1, 1, 0},
        {63.5f, 23.5f, 0.5f, 1, 1, 1}, {31.5f, 23.5f, 0.5f, 1, 0, 1},
    };
    CHECK(D(SetTexture, set_texture_fn, 0, texture));
    CHECK(D(SetTextureStageState, call3_fn, 0, 16, 1));      // MAGFILTER POINT
    CHECK(D(SetTextureStageState, call3_fn, 0, 13, 1));      // ADDRESSU WRAP
    CHECK(D(SetVertexShader, call1_fn, 0x104));
    CHECK(D(DrawPrimitiveUP, draw_up_fn, 6, 2, fan, sizeof fan[0]));

    // Three quads in one buffer. Positions sit half a pixel up and left.
    const float du = 1.0f / 64, dv = 1.0f / 48;
    struct { float x, y, z, w; u32 color; } quads[12];
    for (u32 q = 0; q < 3; ++q) {
        const float left = (q == 2 ? 0.0f : -1.0f) - du;
        for (u32 i = 0; i < 4; ++i) {
            quads[q * 4 + i].x = left + (i == 1 || i == 2 ? 1.0f : 0.0f);
            quads[q * 4 + i].y = dv - (i >= 2 ? 1.0f : 0.0f);
            quads[q * 4 + i].z = q == 1 ? 0.75f : 0.25f;
            quads[q * 4 + i].w = 1;
            quads[q * 4 + i].color = q == 1 ? 0xff00ffff : 0xffff00ff;
        }
    }
    static const u16 indices[6] = {0, 1, 2, 0, 2, 3};
    object *vb = 0, *ib = 0;
    void* data;
    CHECK(D(CreateVertexBuffer, create_buffer_fn, sizeof quads, 8, 0, 1, &vb));
    CHECK(F(vb, 11, lock_buffer_fn)(vb, 0, 0, &data, 0));
    for (u32 i = 0; i < sizeof quads; ++i) ((char*)data)[i] = ((const char*)quads)[i];
    CHECK(F(vb, 12, call0_fn)(vb));
    CHECK(D(CreateIndexBuffer, create_buffer_fn, sizeof indices, 8, 101, 1, &ib));
    CHECK(F(ib, 11, lock_buffer_fn)(ib, 0, sizeof indices, &data, 0));
    for (u32 i = 0; i < sizeof indices; ++i) ((char*)data)[i] = ((const char*)indices)[i];
    CHECK(F(ib, 12, call0_fn)(ib));

    u32 vs = 0, ps = 0;
    static const float mask[4] = {1, 1, 0, 1};
    CHECK(D(CreateVertexShader, vertex_shader_fn, declaration, vs_code, &vs, 0) || !(vs & 1));
    CHECK(D(CreatePixelShader, pixel_shader_fn, ps_code, &ps) || !ps);
    CHECK(D(SetTexture, set_texture_fn, 0, 0));
    CHECK(D(SetVertexShader, call1_fn, vs));
    CHECK(D(GetVertexShader, out_fn, &value) || value != vs);
    CHECK(D(SetTextureStageState, call3_fn, 0, 1, 2));       // COLOROP SELECTARG1
    CHECK(D(SetTextureStageState, call3_fn, 0, 2, 0));       // COLORARG1 DIFFUSE
    CHECK(D(SetStreamSource, stream_fn, 0, vb, sizeof quads[0]));
    CHECK(D(SetIndices, indices_fn, ib, 0));
    CHECK(D(DrawIndexedPrimitive, draw_indexed_fn, 4, 0, 4, 0, 2));
    CHECK(D(SetIndices, indices_fn, ib, 4));
    CHECK(D(DrawIndexedPrimitive, draw_indexed_fn, 4, 0, 4, 0, 2));

    CHECK(D(SetTexture, set_texture_fn, 0, texture));
    CHECK(D(SetPixelShader, call1_fn, ps));
    CHECK(D(SetPixelShaderConstant, constants_fn, 0, mask, 1));
    CHECK(D(SetIndices, indices_fn, ib, 8));
    CHECK(D(DrawIndexedPrimitive, draw_indexed_fn, 4, 0, 4, 0, 2));
    CHECK(F(device, EndScene, call0_fn)(device));

    // Copy the back buffer to system memory in two parts and compare every pixel.
    object *back = 0, *copy = 0;
    CHECK(D(GetBackBuffer, back_buffer_fn, 0, 0, &back));
    CHECK(D(CreateImageSurface, image_fn, 64, 48, 22, &copy));
    static const rect halves[2] = {{0, 0, 64, 20}, {0, 20, 64, 48}};
    static const point places[2] = {{0, 0}, {0, 20}};
    CHECK(D(CopyRects, copy_fn, back, halves, 2, copy, places));
    CHECK(F(copy, 9, lock_rect_fn)(copy, &lr, 0, 0x10));
    u32 matched = 0;
    for (u32 y = 0; y < 48; ++y)
        for (u32 x = 0; x < 64; ++x) {
            const u32 pixel = ((const u32*)((const char*)lr.bits + y * lr.pitch))[x] & 0xffffff;
            if (pixel == expected(x, y)) ++matched;
            else if (x % 16 == 8 && y % 12 == 6) {
                put_hex(x << 16 | y);
                PRINT(" got ");
                put_hex(pixel);
                PRINT(" expected ");
                put_hex(expected(x, y));
                PRINT("\n");
            }
        }
    CHECK(F(copy, 10, call0_fn)(copy));
    CHECK(D(Present, present_fn, 0, 0, 0, 0));

    // Writing a whole mip chain through its first level fills every level.
    object* chain = 0;
    CHECK(D(CreateTexture, create_texture_fn, 8, 8, 0, 0, 21, 1, &chain));
    CHECK(F(chain, 16, lock_level_fn)(chain, 0, &lr, 0, 0));
    u32* texel = lr.bits;
    for (u32 l = 0; l < 4; ++l)
        for (u32 i = 64 >> 2 * l; i--;) *texel++ = 0xff000000 | 0x111111 * (l + 1);
    CHECK(F(chain, 17, call1_fn)(chain, 0));
    texel = lr.bits;
    for (u32 l = 0; l < 4; texel += 64 >> 2 * l, ++l) {
        CHECK(F(chain, 16, lock_level_fn)(chain, l, &lr, 0, 0x10));
        CHECK(lr.bits != texel || *texel != (0xff000000 | 0x111111 * (l + 1)));
        CHECK(F(chain, 17, call1_fn)(chain, l));
    }
    CHECK(D(SetTexture, set_texture_fn, 0, chain));
    CHECK(D(SetRenderState, call2_fn, 7, 0));                // ZENABLE
    CHECK(D(SetPixelShader, call1_fn, 0));
    CHECK(D(SetVertexShader, call1_fn, 0x104));
    CHECK(D(SetTextureStageState, call3_fn, 0, 1, 2));       // COLOROP SELECTARG1
    CHECK(D(SetTextureStageState, call3_fn, 0, 2, 2));       // COLORARG1 TEXTURE
    CHECK(D(SetTextureStageState, call3_fn, 0, 18, 1));      // MIPFILTER POINT
    CHECK(F(device, BeginScene, call0_fn)(device));
    for (u32 l = 0; l < 4; ++l) {
        const float x0 = l * 16 - 0.5f, x1 = x0 + 16;
        struct { float x, y, z, w, u, v; } tile[4] = {
            {x0, -0.5f, 0.5f, 1, 0, 0}, {x1, -0.5f, 0.5f, 1, 1, 0}, {x1, 47.5f, 0.5f, 1, 1, 1}, {x0, 47.5f, 0.5f, 1, 0, 1},
        };
        CHECK(D(SetTextureStageState, call3_fn, 0, 20, l));  // MAXMIPLEVEL
        CHECK(D(DrawPrimitiveUP, draw_up_fn, 6, 2, tile, sizeof tile[0]));
    }
    CHECK(F(device, EndScene, call0_fn)(device));
    CHECK(D(CopyRects, copy_fn, back, halves, 2, copy, places));
    CHECK(F(copy, 9, lock_rect_fn)(copy, &lr, 0, 0x10));
    for (u32 l = 0; l < 4; ++l)
        CHECK((((u32*)((char*)lr.bits + 24 * lr.pitch))[l * 16 + 8] & 0xffffff) != 0x111111 * (l + 1));
    CHECK(F(copy, 10, call0_fn)(copy));

    // Unbind everything the device holds, then every reference must drop to zero.
    CHECK(D(SetTexture, set_texture_fn, 0, 0));
    CHECK(D(SetStreamSource, stream_fn, 0, 0, 0));
    CHECK(D(SetIndices, indices_fn, 0, 0));
    CHECK(D(SetPixelShader, call1_fn, 0));
    CHECK(D(DeleteVertexShader, call1_fn, vs));
    CHECK(D(DeletePixelShader, call1_fn, ps));
    CHECK(!D(DeletePixelShader, call1_fn, ps));
    DROP(back); // counted by the device
    CHECK(DROP(copy) || DROP(chain) || DROP(texture) || DROP(vb) || DROP(ib));
    CHECK(DROP(device));
    CHECK(DROP(d3d));
    DestroyWindow(window);
    CHECK(matched != 64 * 48);
    PRINT("D3D8 verified 3072 pixels and 4 mip levels\n");
    return 0;
}
