#include "api.h"

// Own minimal declarations of the public Win64 binary interface. Vtable
// indices and expected layout are deliberately independent of the runtime.
typedef struct object { void** vtable; } object;
typedef struct { u32 a; u16 b, c; u8 d[8]; } iid;
typedef struct {
    u32 width, height, mips, layers, format, samples, quality, usage, bind, cpu, misc;
} description;
typedef struct { void* data; u32 row, depth; } mapping;
_Static_assert(sizeof(iid) == 16 && sizeof(description) == 44 && sizeof(mapping) == 16, "Win64 ABI");

IMPORT u32 D3D11CreateDevice(void*, u32, void*, u32, const u32*, u32, u32, object**, u32*, object**);
typedef u32 (*query_fn)(object*, const iid*, object**);
typedef u32 (*count_fn)(object*);
typedef void (*get_fn)(object*, object**);
typedef u32 (*texture_fn)(object*, const description*, const void*, object**);
typedef u32 (*view_fn)(object*, object*, const void*, object**);
typedef void (*desc_fn)(object*, description*);
typedef void (*clear_fn)(object*, object*, const float*);
typedef void (*copy_fn)(object*, object*, object*);
typedef u32 (*map_fn)(object*, object*, u32, u32, u32, mapping*);
typedef void (*unmap_fn)(object*, object*, u32);
#define METHOD(o,slot,type) ((type)(o)->vtable[slot])
#define RELEASE(o) METHOD(o,2,count_fn)(o)
#define INVALID 0x80070057u
static const iid unknown = {0, 0, 0, {0xc0, 0, 0, 0, 0, 0, 0, 0x46}};
static const iid device_iid = {0xdb6f6ddb, 0xac77, 0x4e88, {0x82,0x53,0x81,0x9d,0xf9,0xbb,0xf1,0x40}};
static const iid texture_iid = {0x6f15aaf2, 0xd208, 0x4e89, {0x9a,0xb4,0x48,0x95,0x35,0xd3,0x4f,0x9c}};

static int identity(object* object_in, const iid* type) {
    object* out = 0;
    if (METHOD(object_in,0,query_fn)(object_in,type,&out) || out != object_in) return 0;
    if (!RELEASE(out)) return 0;
    u32 n = METHOD(object_in,1,count_fn)(object_in);
    return n >= 2 && RELEASE(object_in) == n - 1;
}

static int render(object* device, object* context, u32 format) {
    static description color = {37,19,1,1,28,1,0,0,0x20,0,0};
    static description staging = {37,19,1,1,28,1,0,3,0,0x20000,0};
    static const float colors[2][4] = {{1.0f,0.5f,0.25f,1.0f}, {0.0f,0.0f,1.0f,0.0f}};
    object *texture = 0, *view = 0, *readback = 0, *out = 0;
    color.format = staging.format = format;
    texture_fn create = METHOD(device,5,texture_fn);
    view_fn target = METHOD(device,9,view_fn);
    if (create(device,&color,0,0) != 1 || create(device,&color,0,&texture) || !texture) return 21;
    if (create(device,&staging,0,&readback) || !readback) return 22;
    if (!identity(texture,&texture_iid)) return 23;
    description actual;
    METHOD(texture,10,desc_fn)(texture,&actual);
    if (actual.width != 37 || actual.height != 19 || actual.format != format || actual.bind != 0x20) return 24;
    if (target(device,readback,0,&view) != INVALID || view) return 25;
    if (target(device,texture,0,0) != 1 || target(device,texture,0,&view) || !view) return 26;
    METHOD(view,7,get_fn)(view,&out);
    if (out != texture || !RELEASE(out) || !identity(view,&unknown)) return 27;
    METHOD(view,3,get_fn)(view,&out);
    if (out != device || !RELEASE(out)) return 28;
    mapping mapped;
    map_fn map = METHOD(context,14,map_fn);
    if (map(context,texture,0,1,0,&mapped) != INVALID ||
        map(context,readback,1,1,0,&mapped) != INVALID) return 29;
    for (u32 pass = 0; pass < 2; ++pass) {
        METHOD(context,50,clear_fn)(context,view,colors[pass]);
        METHOD(context,47,copy_fn)(context,readback,texture);
        if (map(context,readback,0,1,0,&mapped) || !mapped.data || mapped.row < 37 * 4) return 30;
        // Exact 8-bit UNORM quantization and little-endian channel placement.
        const u32 expected = format == 28 ? (pass ? 0x00ff0000 : 0xff4080ff)
                                          : (pass ? 0x000000ff : 0xffff8040);
        for (u32 y = 0; y < 19; ++y) {
            const u32* row = (const u32*)((u8*)mapped.data + y * mapped.row);
            for (u32 x = 0; x < 37; ++x) if (row[x] != expected) return 31 + pass;
        }
        METHOD(context,15,unmap_fn)(context,readback,0);
    }
    if (RELEASE(view) || RELEASE(texture) || RELEASE(readback)) return 33;
    return 0;
}

u32 entry(void) {
    static const u32 levels[] = {0xb000, 0xa100};
    static const description bad = {0,10,1,1,28,1,0,0,0x20,0,0};
    object *device = 0, *context = 0, *other = 0;
    u32 level = 0;
    if (D3D11CreateDevice(0,1,0,0x20,levels,2,6,&device,&level,&context) != INVALID) return 11;
    if (D3D11CreateDevice(0,1,0,0x20,levels,2,7,&device,&level,&context) ||
        !device || !context || level != 0xb000) return 12;
    if (!identity(device,&device_iid) || !identity(context,&unknown)) return 13;
    other = device;
    if (METHOD(device,0,query_fn)(device,&texture_iid,&other) != 0x80004002u || other) return 14;
    if (METHOD(device,37,count_fn)(device) != level || METHOD(device,38,count_fn)(device) != 0x20) return 15;
    METHOD(device,40,get_fn)(device,&other);
    if (other != context || !RELEASE(other)) return 16;
    other = device;
    if (METHOD(device,5,texture_fn)(device,&bad,0,&other) != INVALID || other) return 17;
    int result = render(device, context, 28);
    if (!result) result = render(device, context, 87);
    if (result) return result;
    if (RELEASE(context) || RELEASE(device)) return 18;
    return PRINT("D3D11 Metal verified 2812 pixels in RGBA8 and BGRA8\n") ? 0 : 19;
}
