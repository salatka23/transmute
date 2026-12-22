#include "api.h"

// Sixteen Direct3D 9 features, one 32x32 tile each on a 128x128 back buffer:
// fixed-function lighting, stencil, blending, alpha test, a recorded state
// block, cube and volume textures, shader-model 3 loops and branches, a
// ps_1_1 program, scissoring, a mip level clamp, instancing, an occlusion
// query, rendering into a texture, ColorFill with StretchRect, and
// UpdateTexture. A second frame shows mip chains written through level 0. Programs are assembled here from the documented token
// format and vtable slots follow the published interface order.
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
typedef struct { int row, slice; void* bits; } locked_box;
typedef struct { u16 stream, offset; u8 type, method, usage, index; } element;
typedef struct { int left, top, right, bottom; } rect;
typedef struct { float r, g, b, a; } color4;
typedef struct { color4 diffuse, ambient, specular, emissive; float power; } material;
typedef struct {
    u32 type;
    color4 diffuse, specular, ambient;
    float position[3], direction[3];
    float range, falloff, attenuation0, attenuation1, attenuation2, theta, phi;
} light;
_Static_assert(sizeof(present_params) == 64 && sizeof(locked_box) == 16 && sizeof(light) == 104 && sizeof(material) == 68,
               "Win64 layouts");

typedef u32 (*create_device_fn)(object*, u32, u32, handle, u32, present_params*, object**);
typedef u32 (*clear_fn)(object*, u32, const void*, u32, u32, float, u32);
typedef u32 (*void_fn)(object*);
typedef u32 (*u32_fn)(object*, u32);
typedef u32 (*u32_u32_fn)(object*, u32, u32);
typedef u32 (*u32_u32_u32_fn)(object*, u32, u32, u32);
typedef u32 (*draw_up_fn)(object*, u32, u32, const void*, u32);
typedef u32 (*create_texture_fn)(object*, u32, u32, u32, u32, u32, u32, object**, void*);
typedef u32 (*create_cube_fn)(object*, u32, u32, u32, u32, u32, object**, void*);
typedef u32 (*create_volume_fn)(object*, u32, u32, u32, u32, u32, u32, u32, object**, void*);
typedef u32 (*lock_level_fn)(object*, u32, locked_rect*, const void*, u32);
typedef u32 (*lock_face_fn)(object*, u32, u32, locked_rect*, const void*, u32);
typedef u32 (*lock_box_fn)(object*, u32, locked_box*, const void*, u32);
typedef u32 (*set_object_fn)(object*, object*);
typedef u32 (*set_slot_fn)(object*, u32, object*);
typedef u32 (*get_level_fn)(object*, u32, object**);
typedef u32 (*create_buffer_fn)(object*, u32, u32, u32, u32, object**, void*);
typedef u32 (*lock_buffer_fn)(object*, u32, u32, void**, u32);
typedef u32 (*create_declaration_fn)(object*, const element*, object**);
typedef u32 (*create_shader_fn)(object*, const u32*, object**);
typedef u32 (*constants_fn)(object*, u32, const void*, u32);
typedef u32 (*stream_fn)(object*, u32, object*, u32, u32);
typedef u32 (*draw_indexed_fn)(object*, u32, int, u32, u32, u32, u32);
typedef u32 (*back_buffer_fn)(object*, u32, u32, u32, object**);
typedef u32 (*offscreen_fn)(object*, u32, u32, u32, u32, object**, void*);
typedef u32 (*copy_fn)(object*, object*, object*);
typedef u32 (*lock_rect_fn)(object*, locked_rect*, const void*, u32);
typedef u32 (*transform_fn)(object*, u32, const float*);
typedef u32 (*material_fn)(object*, const material*);
typedef u32 (*light_fn)(object*, u32, const light*);
typedef u32 (*end_block_fn)(object*, object**);
typedef u32 (*scissor_fn)(object*, const rect*);
typedef u32 (*query_fn)(object*, u32, object**);
typedef u32 (*get_data_fn)(object*, void*, u32, u32);
typedef u32 (*stretch_fn)(object*, object*, const rect*, object*, const rect*, u32);
typedef u32 (*fill_fn)(object*, object*, const rect*, u32);

enum {
    GetBackBuffer = 18, GetRasterStatus = 19, CreateTexture = 23, CreateVolumeTexture = 24, CreateCubeTexture = 25,
    CreateVertexBuffer = 26, CreateIndexBuffer = 27, UpdateTexture = 31, GetRenderTargetData = 32,
    StretchRect = 34, ColorFill = 35, CreateOffscreenPlainSurface = 36, SetRenderTarget = 37,
    BeginScene = 41, EndScene = 42, Clear = 43, SetTransform = 44, SetMaterial = 49, SetLight = 51,
    LightEnable = 53, SetRenderState = 57, BeginStateBlock = 60, EndStateBlock = 61, SetTexture = 65,
    SetTextureStageState = 67, SetSamplerState = 69, SetScissorRect = 75, DrawIndexedPrimitive = 82,
    DrawPrimitiveUP = 83, CreateVertexDeclaration = 86, SetVertexDeclaration = 87, SetFVF = 89,
    CreateVertexShader = 91, SetVertexShader = 92, SetVertexShaderConstantF = 94, SetStreamSource = 100,
    SetStreamSourceFreq = 102, SetIndices = 104, CreatePixelShader = 106, SetPixelShader = 107,
    SetPixelShaderConstantB = 113, CreateQuery = 118,
};
enum {
    RS_ZENABLE = 7, RS_ALPHATESTENABLE = 15, RS_SRCBLEND = 19, RS_DESTBLEND = 20, RS_CULLMODE = 22,
    RS_ALPHAREF = 24, RS_ALPHAFUNC = 25, RS_ALPHABLENDENABLE = 27, RS_STENCILENABLE = 52, RS_STENCILPASS = 55,
    RS_STENCILFUNC = 56, RS_STENCILREF = 57, RS_TEXTUREFACTOR = 60, RS_LIGHTING = 137,
    RS_COLORWRITEENABLE = 168, RS_SCISSORTESTENABLE = 174,
};

#define REG(type, n) (0x80000000u | (((type) & 7u) << 28) | (((type) & 0x18u) << 8) | (n))
#define DST(type, n) (REG(type, n) | 0xf0000u)
#define SRC(type, n) (REG(type, n) | 0xe40000u)
enum { TEMP = 0, INPUT = 1, CONST = 2, TEXTURE = 3, RASTOUT = 4, ATTROUT = 5, OUTPUT = 6, CONSTINT = 7,
       COLOROUT = 8, SAMPLER = 10, CONSTBOOL = 14 };
#define F32(x) (x)

// vs_3_0: o0 = v0; r0 = c4 (defined zero); repeat i0 (4) times r0 += c5; o1 = r0.
static const u32 vs3[] = {
    0xfffe0300,
    0x05000051, DST(CONST, 4), 0, 0, 0, 0,
    0x05000030, DST(CONSTINT, 0), 4, 0, 0, 0,
    0x0200001f, 0x80000000, DST(INPUT, 0),
    0x0200001f, 0x80000000, DST(OUTPUT, 0),
    0x0200001f, 0x8000000a, DST(OUTPUT, 1),
    0x02000001, DST(OUTPUT, 0), SRC(INPUT, 0),
    0x02000001, DST(TEMP, 0), SRC(CONST, 4),
    0x01000026, SRC(CONSTINT, 0),
    0x03000002, DST(TEMP, 0), SRC(TEMP, 0), SRC(CONST, 5),
    0x00000027,
    0x02000001, DST(OUTPUT, 1), SRC(TEMP, 0),
    0x0000ffff,
};
// ps_3_0: if b0 then oC0 = v0 (color0) else oC0 = c0.
static const u32 ps3[] = {
    0xffff0300,
    0x0200001f, 0x8000000a, DST(INPUT, 0),
    0x01000028, SRC(CONSTBOOL, 0),
    0x02000001, DST(COLOROUT, 0), SRC(INPUT, 0),
    0x0000002a,
    0x02000001, DST(COLOROUT, 0), SRC(CONST, 0),
    0x0000002b,
    0x0000ffff,
};
// ps_1_1: tex t0; r0 = t0 * v0.
static const u32 ps11[] = {
    0xffff0101,
    0x00000042, DST(TEXTURE, 0),
    0x00000005, DST(TEMP, 0), SRC(TEXTURE, 0), SRC(INPUT, 0),
    0x0000ffff,
};
// vs_2_0 for instancing: oPos = v0 + v1 (per-instance offset), oD0 = v2.
static const u32 vs_instanced[] = {
    0xfffe0200,
    0x0200001f, 0x80000000, DST(INPUT, 0),
    0x0200001f, 0x80000005, DST(INPUT, 1),
    0x0200001f, 0x8000000a, DST(INPUT, 2),
    0x03000002, DST(RASTOUT, 0), SRC(INPUT, 0), SRC(INPUT, 1),
    0x02000001, DST(ATTROUT, 0), SRC(INPUT, 2),
    0x0000ffff,
};

typedef struct { float x, y, z, w; u32 color; } rhw_vertex;
typedef struct { float x, y, z, w, u, v; } tex_vertex;
typedef struct { float x, y, z, w, u, v, s; } tex3_vertex;

static object* device;
static u32 failures;

#define CHECK(x) do { if (x) { PRINT("failed: " #x "\n"); return 1; } } while (0)
#define RS(state, value) F(device, SetRenderState, u32_u32_fn)(device, state, value)
#define TSS(stage, type, value) F(device, SetTextureStageState, u32_u32_u32_fn)(device, stage, type, value)

static float tile_x(u32 t) { return (float)(t % 4 * 32); }
static float tile_y(u32 t) { return (float)(t / 4 * 32); }

// A pretransformed quad over [x0, x1) x [y0, y1), pixel centers on integers.
static u32 quad(float x0, float y0, float x1, float y1, u32 color) {
    const rhw_vertex v[4] = {
        {x0 - 0.5f, y0 - 0.5f, 0.5f, 1, color}, {x1 - 0.5f, y0 - 0.5f, 0.5f, 1, color},
        {x0 - 0.5f, y1 - 0.5f, 0.5f, 1, color}, {x1 - 0.5f, y1 - 0.5f, 0.5f, 1, color},
    };
    F(device, SetFVF, u32_fn)(device, 0x44);
    return F(device, DrawPrimitiveUP, draw_up_fn)(device, 5, 2, v, sizeof v[0]);
}
static u32 tile_quad(u32 t, u32 color) { return quad(tile_x(t), tile_y(t), tile_x(t) + 32, tile_y(t) + 32, color); }

static u32 textured_tile(u32 t) {
    const float x0 = tile_x(t) - 0.5f, y0 = tile_y(t) - 0.5f, x1 = x0 + 32, y1 = y0 + 32;
    const tex_vertex v[4] = {{x0, y0, 0.5f, 1, 0, 0}, {x1, y0, 0.5f, 1, 1, 0}, {x0, y1, 0.5f, 1, 0, 1}, {x1, y1, 0.5f, 1, 1, 1}};
    F(device, SetFVF, u32_fn)(device, 0x104);
    return F(device, DrawPrimitiveUP, draw_up_fn)(device, 5, 2, v, sizeof v[0]);
}

// Three-component texture coordinates, constant over the tile.
static u32 direction_tile(u32 t, float s, float u, float v) {
    const float x0 = tile_x(t) - 0.5f, y0 = tile_y(t) - 0.5f, x1 = x0 + 32, y1 = y0 + 32;
    const tex3_vertex q[4] = {{x0, y0, 0.5f, 1, s, u, v}, {x1, y0, 0.5f, 1, s, u, v},
                              {x0, y1, 0.5f, 1, s, u, v}, {x1, y1, 0.5f, 1, s, u, v}};
    F(device, SetFVF, u32_fn)(device, 0x104 | 0x10000); // XYZRHW, TEX1, TEXCOORDSIZE3(0)
    return F(device, DrawPrimitiveUP, draw_up_fn)(device, 5, 2, q, sizeof q[0]);
}

static object* solid_texture(u32 pool, u32 color) {
    object* t = 0;
    locked_rect lr;
    if (F(device, CreateTexture, create_texture_fn)(device, 1, 1, 1, 0, 21, pool, &t, 0)) return 0;
    if (F(t, 19, lock_level_fn)(t, 0, &lr, 0, 0)) return 0;
    *(u32*)lr.bits = color;
    F(t, 20, u32_fn)(t, 0);
    return t;
}

static void put_hex(u32 value) {
    static const char digits[] = "0123456789abcdef";
    char text[8];
    for (int i = 0; i < 8; ++i) text[i] = digits[(value >> (28 - 4 * i)) & 15];
    print_text(text, 8);
}

static int near(u32 a, u32 b) {
    for (int shift = 0; shift < 24; shift += 8) {
        const int d = (int)((a >> shift) & 255) - (int)((b >> shift) & 255);
        if (d > 2 || d < -2) return 0;
    }
    return 1;
}

static const locked_rect* pixels;
static void expect(u32 tile, u32 dx, u32 dy, u32 color) {
    const u32 x = tile % 4 * 32 + dx, y = tile / 4 * 32 + dy;
    const u32 got = ((const u32*)((const char*)pixels->bits + y * pixels->pitch))[x] & 0xffffff;
    if (near(got, color)) return;
    ++failures;
    PRINT("tile ");
    put_hex(tile);
    PRINT(" got ");
    put_hex(got);
    PRINT(" expected ");
    put_hex(color);
    PRINT("\n");
}

// Fills every level of a mip chain through the address of its first one, as
// some games do. Level n gets the grey 0x11 * (n + 1).
static u32 grey(u32 level) { return 0xff000000 | 0x111111 * (level + 1); }
static void fill_chain(u32* bits, u32 size, u32 levels, int volume) {
    for (u32 l = 0; l < levels; ++l, size /= 2)
        for (u32 i = size * size * (volume ? size : 1); i--;) *bits++ = grey(l);
}

// Programs measure the refresh rate by waiting for the beam to leave the
// picture and come back.
typedef struct { u32 blank, line; } raster_status;
typedef u32 (*raster_fn)(object*, u32, raster_status*);
static int beam(void) {
    raster_status now = {2, 0};
    CHECK(F(device, GetRasterStatus, raster_fn)(device, 1, &now) != 0x8876086c);
    for (u32 wanted = 0; wanted < 4; ++wanted) {
        do {
            CHECK(F(device, GetRasterStatus, raster_fn)(device, 0, &now));
            CHECK(now.blank > 1 || (now.blank && now.line));
        } while (now.blank != (wanted & 1));
    }
    return 0;
}

enum { FLAT, CUBE, VOLUME };
static u32 lock_chain(object* t, int kind, u32 face, u32 level, char** bits) {
    locked_box lb;
    locked_rect lr;
    const u32 result = kind == CUBE ? F(t, 19, lock_face_fn)(t, face, level, &lr, 0, 0)
                     : kind == FLAT ? F(t, 19, lock_level_fn)(t, level, &lr, 0, 0)
                                    : F(t, 19, lock_box_fn)(t, level, &lb, 0, 0);
    *bits = kind == VOLUME ? lb.bits : lr.bits;
    return result;
}
static u32 unlock_chain(object* t, int kind, u32 face, u32 level) {
    return kind == CUBE ? F(t, 20, u32_u32_fn)(t, face, level) : F(t, 20, u32_fn)(t, level);
}

// The levels of one face, `size` texels wide at the top, share one block.
static u32 check_chain(object* t, int kind, u32 face, u32 size, u32 levels) {
    char *first, *bits;
    CHECK(lock_chain(t, kind, face, 0, &first));
    fill_chain((u32*)first, size, levels, kind == VOLUME);
    CHECK(unlock_chain(t, kind, face, 0));
    for (u32 l = 0; l < levels; ++l, size /= 2) {
        CHECK(lock_chain(t, kind, face, l, &bits));
        CHECK(bits != first || *(u32*)bits != grey(l));
        CHECK(unlock_chain(t, kind, face, l));
        first += size * size * (kind == VOLUME ? size : 1) * 4;
    }
    return 0;
}

static u32 mip_chains(object* back) {
    object *flat = 0, *cube = 0, *volume = 0, *staging = 0, *updated = 0, *copy = 0;
    CHECK(F(device, CreateTexture, create_texture_fn)(device, 32, 32, 0, 0, 21, 1, &flat, 0));
    CHECK(F(device, CreateCubeTexture, create_cube_fn)(device, 8, 0, 0, 21, 1, &cube, 0));
    CHECK(F(device, CreateVolumeTexture, create_volume_fn)(device, 4, 4, 4, 0, 0, 21, 1, &volume, 0));
    CHECK(F(device, CreateTexture, create_texture_fn)(device, 4, 4, 0, 0, 21, 2, &staging, 0));
    CHECK(F(device, CreateTexture, create_texture_fn)(device, 4, 4, 0, 0, 21, 0, &updated, 0));
    CHECK(check_chain(flat, FLAT, 0, 32, 6));
    for (u32 face = 0; face < 6; ++face) CHECK(check_chain(cube, CUBE, face, 8, 4));
    CHECK(check_chain(volume, VOLUME, 0, 4, 3));
    CHECK(check_chain(staging, FLAT, 0, 4, 3));
    CHECK(F(device, UpdateTexture, copy_fn)(device, staging, updated));

    // One tile per level, 6 + 4 + 3 + 3.
    object* const all[4] = {flat, cube, volume, updated};
    static const u32 counts[4] = {6, 4, 3, 3};
    CHECK(F(device, BeginScene, void_fn)(device));
    CHECK(F(device, SetSamplerState, u32_u32_u32_fn)(device, 0, 7, 1)); // MIPFILTER POINT
    for (u32 i = 0, tile = 0; i < 4; ++i) {
        CHECK(F(device, SetTexture, set_slot_fn)(device, 0, all[i]));
        for (u32 l = 0; l < counts[i]; ++l, ++tile) {
            CHECK(F(device, SetSamplerState, u32_u32_u32_fn)(device, 0, 9, l)); // MAXMIPLEVEL
            CHECK(i == 1 ? direction_tile(tile, 0.1f, 0.2f, -1) : i == 2 ? direction_tile(tile, 0.5f, 0.5f, 0.5f)
                                                                        : textured_tile(tile));
        }
    }
    CHECK(F(device, SetTexture, set_slot_fn)(device, 0, 0));
    CHECK(F(device, EndScene, void_fn)(device));
    locked_rect lr;
    CHECK(F(device, CreateOffscreenPlainSurface, offscreen_fn)(device, 128, 128, 22, 2, &copy, 0));
    CHECK(F(device, GetRenderTargetData, copy_fn)(device, back, copy));
    CHECK(F(copy, 13, lock_rect_fn)(copy, &lr, 0, 0x10));
    pixels = &lr;
    for (u32 i = 0, tile = 0; i < 4; ++i)
        for (u32 l = 0; l < counts[i]; ++l, ++tile) expect(tile, 16, 16, grey(l) & 0xffffff);
    CHECK(F(copy, 14, void_fn)(copy));
    CHECK(DROP(flat) || DROP(cube) || DROP(volume) || DROP(staging) || DROP(updated) || DROP(copy));
    return 0;
}

u32 entry(void) {
    object* d3d = (object*)Direct3DCreate9(32);
    CHECK(!d3d);
    handle window = CreateWindowExW(0, W("STATIC"), W("d3d9"), 0, 0, 0, 128, 128, 0, 0, GetModuleHandleW(0), 0);
    present_params pp = {128, 128, 22, 1, 0, 0, 1, window, 1, 1, 75, 0, 0, 0};
    CHECK(F(d3d, 16, create_device_fn)(d3d, 0, 1, window, 0x40, &pp, &device) || !device);
    object* back = 0;
    CHECK(F(device, GetBackBuffer, back_buffer_fn)(device, 0, 0, 0, &back));

    CHECK(F(device, Clear, clear_fn)(device, 0, 0, 7, 0xff0000ff, 1.0f, 0));
    CHECK(F(device, BeginScene, void_fn)(device));
    CHECK(RS(RS_CULLMODE, 1));
    CHECK(RS(RS_LIGHTING, 0));

    // 0: a directional light at 60 degrees to the normal halves red.
    {
        const material m = {{1, 0, 0, 1}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, 0};
        const light l = {3, {1, 1, 1, 1}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0}, {0, -0.8660254f, 0.5f}, 0, 0, 0, 0, 0, 0, 0};
        const struct { float x, y, z, nx, ny, nz; } v[4] = {
            {-1, 1, 0.5f, 0, 0, -1}, {-0.5f, 1, 0.5f, 0, 0, -1}, {-1, 0.5f, 0.5f, 0, 0, -1}, {-0.5f, 0.5f, 0.5f, 0, 0, -1},
        };
        CHECK(F(device, SetMaterial, material_fn)(device, &m));
        CHECK(F(device, SetLight, light_fn)(device, 0, &l));
        CHECK(F(device, LightEnable, u32_u32_fn)(device, 0, 1));
        CHECK(RS(RS_LIGHTING, 1));
        CHECK(F(device, SetFVF, u32_fn)(device, 0x12));
        CHECK(F(device, DrawPrimitiveUP, draw_up_fn)(device, 5, 2, v, sizeof v[0]));
        CHECK(RS(RS_LIGHTING, 0));
    }

    // 1: the left half writes stencil 1 without color; green passes only there.
    CHECK(RS(RS_STENCILENABLE, 1));
    CHECK(RS(RS_STENCILFUNC, 8));
    CHECK(RS(RS_STENCILPASS, 3));
    CHECK(RS(RS_STENCILREF, 1));
    CHECK(RS(RS_COLORWRITEENABLE, 0));
    CHECK(quad(tile_x(1), tile_y(1), tile_x(1) + 16, tile_y(1) + 32, 0xffffffff));
    CHECK(RS(RS_COLORWRITEENABLE, 15));
    CHECK(RS(RS_STENCILFUNC, 3));
    CHECK(RS(RS_STENCILPASS, 1));
    CHECK(tile_quad(1, 0xff00ff00));
    CHECK(RS(RS_STENCILENABLE, 0));

    // 2: half-transparent red over the blue clear.
    CHECK(RS(RS_ALPHABLENDENABLE, 1));
    CHECK(RS(RS_SRCBLEND, 5));
    CHECK(RS(RS_DESTBLEND, 6));
    CHECK(tile_quad(2, 0x80ff0000));
    CHECK(RS(RS_ALPHABLENDENABLE, 0));

    // 3: alpha 0x40 fails "greater than 0x80".
    CHECK(RS(RS_ALPHATESTENABLE, 1));
    CHECK(RS(RS_ALPHAREF, 0x80));
    CHECK(RS(RS_ALPHAFUNC, 5));
    CHECK(tile_quad(3, 0x40ffffff));
    CHECK(RS(RS_ALPHATESTENABLE, 0));

    // 4: a recorded state block selects the texture factor.
    object* block = 0;
    CHECK(F(device, BeginStateBlock, void_fn)(device));
    CHECK(RS(RS_TEXTUREFACTOR, 0xffffff00));
    CHECK(TSS(0, 1, 2));
    CHECK(TSS(0, 2, 3));
    CHECK(F(device, EndStateBlock, end_block_fn)(device, &block) || !block);
    CHECK(F(block, 5, void_fn)(block));
    CHECK(tile_quad(4, 0xff808080));
    CHECK(TSS(0, 1, 4));
    CHECK(TSS(0, 2, 2));

    // 5: a cube map looked up along +X.
    object* cube = 0;
    CHECK(F(device, CreateCubeTexture, create_cube_fn)(device, 1, 1, 0, 21, 1, &cube, 0));
    static const u32 faces[6] = {0xffff0000, 0xff00ff00, 0xff0000ff, 0xffffff00, 0xff00ffff, 0xffff00ff};
    for (u32 face = 0; face < 6; ++face) {
        locked_rect lr;
        CHECK(F(cube, 19, lock_face_fn)(cube, face, 0, &lr, 0, 0));
        *(u32*)lr.bits = faces[face];
        CHECK(F(cube, 20, u32_u32_fn)(cube, face, 0));
    }
    CHECK(F(device, SetTexture, set_slot_fn)(device, 0, cube));
    CHECK(direction_tile(5, 1, 0.1f, 0.2f));

    // 6: a 1x1x2 volume sampled in its second slice.
    object* volume = 0;
    CHECK(F(device, CreateVolumeTexture, create_volume_fn)(device, 1, 1, 2, 1, 0, 21, 1, &volume, 0));
    locked_box box;
    CHECK(F(volume, 19, lock_box_fn)(volume, 0, &box, 0, 0));
    *(u32*)box.bits = 0xffff0000;
    *(u32*)((char*)box.bits + box.slice) = 0xff00ff00;
    CHECK(F(volume, 20, u32_fn)(volume, 0));
    CHECK(F(device, SetTexture, set_slot_fn)(device, 0, volume));
    CHECK(direction_tile(6, 0.5f, 0.5f, 0.75f));
    CHECK(F(device, SetTexture, set_slot_fn)(device, 0, 0));

    // 7: shader model 3 loop and branch.
    object *vs = 0, *ps = 0, *decl = 0;
    static const element position_only[] = {{0, 0, 3, 0, 0, 0}, {0xff, 0, 17, 0, 0, 0}};
    static const float quarter[4] = {0.25f, 0, 0, 0.25f};
    static const int yes[1] = {1};
    CHECK(F(device, CreateVertexShader, create_shader_fn)(device, vs3, &vs));
    CHECK(F(device, CreatePixelShader, create_shader_fn)(device, ps3, &ps));
    CHECK(F(device, CreateVertexDeclaration, create_declaration_fn)(device, position_only, &decl));
    CHECK(F(device, SetVertexShader, set_object_fn)(device, vs));
    CHECK(F(device, SetPixelShader, set_object_fn)(device, ps));
    CHECK(F(device, SetVertexDeclaration, set_object_fn)(device, decl));
    CHECK(F(device, SetVertexShaderConstantF, constants_fn)(device, 5, quarter, 1));
    CHECK(F(device, SetPixelShaderConstantB, constants_fn)(device, 0, yes, 1));
    {
        const float v[4][4] = {{0.5f, 0.5f, 0.5f, 1}, {1, 0.5f, 0.5f, 1}, {0.5f, 0, 0.5f, 1}, {1, 0, 0.5f, 1}};
        CHECK(F(device, DrawPrimitiveUP, draw_up_fn)(device, 5, 2, v, sizeof v[0]));
    }
    CHECK(F(device, SetVertexShader, set_object_fn)(device, 0));
    CHECK(F(device, SetPixelShader, set_object_fn)(device, 0));

    // 8: ps_1_1 modulates a green texel by half-grey diffuse.
    object* green = solid_texture(1, 0xff00ff00);
    object* ps1 = 0;
    CHECK(!green);
    CHECK(F(device, CreatePixelShader, create_shader_fn)(device, ps11, &ps1));
    CHECK(F(device, SetTexture, set_slot_fn)(device, 0, green));
    CHECK(F(device, SetPixelShader, set_object_fn)(device, ps1));
    {
        const float x0 = tile_x(8) - 0.5f, y0 = tile_y(8) - 0.5f, x1 = x0 + 32, y1 = y0 + 32;
        const struct { float x, y, z, w; u32 c; float u, v; } q[4] = {
            {x0, y0, 0.5f, 1, 0xff808080, 0, 0}, {x1, y0, 0.5f, 1, 0xff808080, 1, 0},
            {x0, y1, 0.5f, 1, 0xff808080, 0, 1}, {x1, y1, 0.5f, 1, 0xff808080, 1, 1},
        };
        CHECK(F(device, SetFVF, u32_fn)(device, 0x144));
        CHECK(F(device, DrawPrimitiveUP, draw_up_fn)(device, 5, 2, q, sizeof q[0]));
    }
    CHECK(F(device, SetPixelShader, set_object_fn)(device, 0));
    CHECK(F(device, SetTexture, set_slot_fn)(device, 0, 0));

    // 9: the scissor keeps the left half.
    const rect scissor = {(int)tile_x(9), (int)tile_y(9), (int)tile_x(9) + 16, (int)tile_y(9) + 32};
    CHECK(F(device, SetScissorRect, scissor_fn)(device, &scissor));
    CHECK(RS(RS_SCISSORTESTENABLE, 1));
    CHECK(tile_quad(9, 0xffffffff));
    CHECK(RS(RS_SCISSORTESTENABLE, 0));

    // 10: MAXMIPLEVEL 2 samples the 1x1 level of a 4x4 texture.
    object* mips = 0;
    static const u32 level_colors[3] = {0xffff0000, 0xff00ff00, 0xffffffff};
    CHECK(F(device, CreateTexture, create_texture_fn)(device, 4, 4, 3, 0, 21, 1, &mips, 0));
    for (u32 level = 0; level < 3; ++level) {
        locked_rect lr;
        const u32 size = 4 >> level;
        CHECK(F(mips, 19, lock_level_fn)(mips, level, &lr, 0, 0));
        for (u32 y = 0; y < size; ++y)
            for (u32 x = 0; x < size; ++x) ((u32*)((char*)lr.bits + y * lr.pitch))[x] = level_colors[level];
        CHECK(F(mips, 20, u32_fn)(mips, level));
    }
    CHECK(F(device, SetTexture, set_slot_fn)(device, 0, mips));
    CHECK(F(device, SetSamplerState, u32_u32_u32_fn)(device, 0, 7, 1)); // MIPFILTER POINT
    CHECK(F(device, SetSamplerState, u32_u32_u32_fn)(device, 0, 9, 2)); // MAXMIPLEVEL
    CHECK(textured_tile(10));
    CHECK(F(device, SetSamplerState, u32_u32_u32_fn)(device, 0, 9, 0));
    CHECK(F(device, SetSamplerState, u32_u32_u32_fn)(device, 0, 7, 0));
    CHECK(F(device, SetTexture, set_slot_fn)(device, 0, 0));

    // 11: two instances of one half-tile quad, offset and colored per instance.
    object *geometry = 0, *instances = 0, *indices = 0, *instanced_vs = 0, *instanced_decl = 0;
    static const element instanced_layout[] = {
        {0, 0, 1, 0, 0, 0}, {1, 0, 3, 0, 5, 0}, {1, 16, 4, 0, 10, 0}, {0xff, 0, 17, 0, 0, 0},
    };
    static const float corners[4][2] = {{0, 0}, {0.25f, 0}, {0, -0.5f}, {0.25f, -0.5f}};
    static const struct { float x, y, z, w; u32 color; } offsets[2] = {
        {0.5f, 0, 0.5f, 0, 0xffff0000}, {0.75f, 0, 0.5f, 0, 0xff00ff00},
    };
    static const u16 strip[6] = {0, 1, 2, 2, 1, 3};
    void* data;
    CHECK(F(device, CreateVertexBuffer, create_buffer_fn)(device, sizeof corners, 0, 0, 1, &geometry, 0));
    CHECK(F(geometry, 11, lock_buffer_fn)(geometry, 0, 0, &data, 0));
    for (u32 i = 0; i < sizeof corners; ++i) ((char*)data)[i] = ((const char*)corners)[i];
    CHECK(F(geometry, 12, void_fn)(geometry));
    CHECK(F(device, CreateVertexBuffer, create_buffer_fn)(device, sizeof offsets, 0, 0, 1, &instances, 0));
    CHECK(F(instances, 11, lock_buffer_fn)(instances, 0, 0, &data, 0));
    for (u32 i = 0; i < sizeof offsets; ++i) ((char*)data)[i] = ((const char*)offsets)[i];
    CHECK(F(instances, 12, void_fn)(instances));
    CHECK(F(device, CreateIndexBuffer, create_buffer_fn)(device, sizeof strip, 0, 101, 1, &indices, 0));
    CHECK(F(indices, 11, lock_buffer_fn)(indices, 0, 0, &data, 0));
    for (u32 i = 0; i < sizeof strip; ++i) ((char*)data)[i] = ((const char*)strip)[i];
    CHECK(F(indices, 12, void_fn)(indices));
    CHECK(F(device, CreateVertexShader, create_shader_fn)(device, vs_instanced, &instanced_vs));
    CHECK(F(device, CreateVertexDeclaration, create_declaration_fn)(device, instanced_layout, &instanced_decl));
    CHECK(F(device, SetVertexShader, set_object_fn)(device, instanced_vs));
    CHECK(F(device, SetVertexDeclaration, set_object_fn)(device, instanced_decl));
    CHECK(F(device, SetStreamSource, stream_fn)(device, 0, geometry, 0, 8));
    CHECK(F(device, SetStreamSource, stream_fn)(device, 1, instances, 0, sizeof offsets[0]));
    CHECK(F(device, SetStreamSourceFreq, u32_u32_fn)(device, 0, 0x40000000 | 2));
    CHECK(F(device, SetStreamSourceFreq, u32_u32_fn)(device, 1, 0x80000000 | 1));
    CHECK(F(device, SetIndices, set_object_fn)(device, indices));
    CHECK(F(device, DrawIndexedPrimitive, draw_indexed_fn)(device, 4, 0, 0, 4, 0, 2));
    CHECK(F(device, SetStreamSourceFreq, u32_u32_fn)(device, 0, 1));
    CHECK(F(device, SetStreamSourceFreq, u32_u32_fn)(device, 1, 1));
    CHECK(F(device, SetVertexShader, set_object_fn)(device, 0));

    // 12: an occlusion query counts the tile's 1024 samples.
    object* query = 0;
    u32 samples = 0;
    CHECK(F(device, CreateQuery, query_fn)(device, 9, &query));
    CHECK(F(query, 6, u32_fn)(query, 2));
    CHECK(tile_quad(12, 0xff808080));
    CHECK(F(query, 6, u32_fn)(query, 1));
    for (u32 tries = 0; F(query, 7, get_data_fn)(query, &samples, 4, 1) == 1 && tries < 1000; ++tries) {}
    CHECK(samples != 1024);

    // 13: render into a texture, then draw it.
    object *target = 0, *target_surface = 0;
    CHECK(F(device, CreateTexture, create_texture_fn)(device, 32, 32, 1, 1, 21, 0, &target, 0));
    CHECK(F(target, 18, get_level_fn)(target, 0, &target_surface));
    CHECK(F(device, SetRenderTarget, set_slot_fn)(device, 0, target_surface));
    CHECK(F(device, Clear, clear_fn)(device, 0, 0, 1, 0xffff00ff, 1.0f, 0));
    CHECK(F(device, SetRenderTarget, set_slot_fn)(device, 0, back));
    CHECK(F(device, SetTexture, set_slot_fn)(device, 0, target));
    CHECK(textured_tile(13));
    CHECK(F(device, SetTexture, set_slot_fn)(device, 0, 0));

    // 14: ColorFill part of the render target, then StretchRect it onto the tile.
    const rect fill = {0, 0, 16, 16};
    const rect tile14 = {(int)tile_x(14), (int)tile_y(14), (int)tile_x(14) + 32, (int)tile_y(14) + 32};
    CHECK(F(device, ColorFill, fill_fn)(device, target_surface, &fill, 0xff00ffff));
    CHECK(F(device, StretchRect, stretch_fn)(device, target_surface, &fill, back, &tile14, 1));

    // 15: UpdateTexture copies a system-memory texture into a managed-free default one.
    object* staging = solid_texture(2, 0xffffff00);
    object* updated = 0;
    CHECK(!staging);
    CHECK(F(device, CreateTexture, create_texture_fn)(device, 1, 1, 1, 0, 21, 0, &updated, 0));
    CHECK(F(device, UpdateTexture, copy_fn)(device, staging, updated));
    CHECK(F(device, SetTexture, set_slot_fn)(device, 0, updated));
    CHECK(textured_tile(15));
    CHECK(F(device, SetTexture, set_slot_fn)(device, 0, 0));
    CHECK(F(device, EndScene, void_fn)(device));

    object* copy = 0;
    locked_rect lr;
    CHECK(F(device, CreateOffscreenPlainSurface, offscreen_fn)(device, 128, 128, 22, 2, &copy, 0));
    CHECK(F(device, GetRenderTargetData, copy_fn)(device, back, copy));
    CHECK(F(copy, 13, lock_rect_fn)(copy, &lr, 0, 0x10));
    pixels = &lr;
    expect(0, 16, 16, 0x800000);
    expect(1, 8, 16, 0x00ff00);
    expect(1, 24, 16, 0x0000ff);
    expect(2, 16, 16, 0x800080);
    expect(3, 16, 16, 0x0000ff);
    expect(4, 16, 16, 0xffff00);
    expect(5, 16, 16, 0xff0000);
    expect(6, 16, 16, 0x00ff00);
    expect(7, 16, 16, 0xff0000);
    expect(8, 16, 16, 0x008000);
    expect(9, 8, 16, 0xffffff);
    expect(9, 24, 16, 0x0000ff);
    expect(10, 16, 16, 0xffffff);
    expect(11, 8, 16, 0xff0000);
    expect(11, 24, 16, 0x00ff00);
    expect(12, 16, 16, 0x808080);
    expect(13, 16, 16, 0xff00ff);
    expect(14, 16, 16, 0x00ffff);
    expect(15, 16, 16, 0xffff00);
    CHECK(F(copy, 14, void_fn)(copy));
    CHECK(mip_chains(back));
    CHECK(beam());

    CHECK(F(device, SetStreamSource, stream_fn)(device, 0, 0, 0, 0));
    CHECK(F(device, SetStreamSource, stream_fn)(device, 1, 0, 0, 0));
    CHECK(F(device, SetIndices, set_object_fn)(device, 0));
    CHECK(F(device, SetVertexDeclaration, set_object_fn)(device, 0));
    DROP(back);
    DROP(target_surface);
    object* owned[] = {copy, block, cube, volume, vs, ps, decl, green, ps1, mips, geometry, instances, indices,
                       instanced_vs, instanced_decl, query, target, staging, updated};
    for (u32 i = 0; i < sizeof owned / sizeof owned[0]; ++i) CHECK(DROP(owned[i]));
    CHECK(DROP(device));
    CHECK(DROP(d3d));
    DestroyWindow(window);
    CHECK(failures);
    PRINT("D3D9 pipeline verified 16 features and 16 mip levels\n");
    return 0;
}
