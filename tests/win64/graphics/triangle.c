#include "api.h"

// All data, including the unsigned shader-model 4 test programs, is built
// locally by this guest. No shader compiler, packaged assets or SDK are used.
typedef struct object { void** vtable; } object;
typedef struct { u32 width,height,mips,layers,format,samples,quality,usage,bind,cpu,misc; } texture;
typedef struct { u32 size,usage,bind,cpu,misc,stride; } buffer;
typedef struct { const void* data; u32 pitch,slice; } initial;
typedef struct { const char* name; u32 index,format,slot,offset,classification,step; } element;
typedef struct { float left,top,width,height,near_z,far_z; } viewport;
typedef struct { void* data; u32 row,depth; } mapping;
_Static_assert(sizeof(element)==32 && sizeof(buffer)==24 && sizeof(initial)==16, "Win64 descriptors");

IMPORT u32 D3D11CreateDevice(void*, u32, void*, u32, const u32*, u32, u32, object**, u32*, object**);
typedef u32 (*create_fn)(object*,const void*,const void*,object**);
typedef u32 (*shader_fn)(object*,const u32*,u64,void*,object**);
typedef u32 (*layout_fn)(object*,const element*,u32,const u32*,u64,object**);
typedef void (*bind_fn)(object*,object*,object**,u32);
typedef void (*ia_fn)(object*,object*);
typedef void (*vb_fn)(object*,u32,u32,object**,const u32*,const u32*);
typedef void (*topology_fn)(object*,u32);
typedef void (*target_fn)(object*,u32,object**,object*);
typedef void (*viewport_fn)(object*,u32,const viewport*);
typedef void (*draw_fn)(object*,u32,u32);
typedef void (*clear_fn)(object*,object*,const float*);
typedef void (*copy_fn)(object*,object*,object*);
typedef u32 (*map_fn)(object*,object*,u32,u32,u32,mapping*);
typedef void (*unmap_fn)(object*,object*,u32);
typedef u32 (*count_fn)(object*);
typedef void (*reset_fn)(object*);
#define F(o,n,t) ((t)(o)->vtable[n])
#define DROP(o) F(o,2,count_fn)(o)

// vs_4_0 reads float4 POSITION and COLOR and passes them through. Pixel
// program 1 permutes channels. Program 2 multiplies the interpolated color
// by a four-component immediate. Program 3 is intentionally unsupported.
static const u32 vs[] = {
    0x10040,26,
    0x0300005f,0x1010f2,0, 0x0300005f,0x1010f2,1,
    0x04000067,0x1020f2,0,1, 0x03000065,0x1020f2,1,
    0x05000036,0x1020f2,0,0x101e46,0,
    0x05000036,0x1020f2,1,0x101e46,1,
    0x0100003e
};
static const u32 ps_swizzle[] = {
    0x40,14, 0x03001062,0x1010f2,1, 0x03000065,0x1020f2,0,
    0x05000036,0x1020f2,0,0x101c66,1, 0x0100003e
};
static const u32 ps_mul[] = {
    0x40,19, 0x03001062,0x1010f2,1, 0x03000065,0x1020f2,0,
    0x0a000038,0x1020f2,0,0x101e46,1,0x4002,0,0,0x3f800000,0x3f800000,
    0x0100003e
};
_Static_assert(sizeof(vs)==26*4 && sizeof(ps_swizzle)==14*4 && sizeof(ps_mul)==19*4, "SM4 lengths");

typedef struct { const char* text; u32 reg, system; } signature;
static const signature vs_inputs[] = {{"POSITION",0,0},{"COLOR",1,0}};
static const signature vs_outputs[] = {{"SV_Position",0,1},{"COLOR",1,0}};
static const signature ps_inputs[] = {{"COLOR",1,0}};
static const signature ps_outputs[] = {{"SV_Target",0,64}};

static u32 add_signature(u32* b, u32 kind, const signature* s, u32 n) {
    b[0] = kind;
    u32* data = b + 2;
    data[0] = n;
    data[1] = 8;
    u32 pos = 8 + n * 24;
    for (u32 slot = 0; slot < n; ++slot) {
        u32* record = data + 2 + slot * 6;
        record[0] = pos;
        record[1] = 0;
        record[2] = s[slot].system;
        record[3] = 3; // float32
        record[4] = s[slot].reg;
        record[5] = kind == 0x4e475349 ? 0xf0f : 0xf;
        const char* label = s[slot].text;
        while (*label) ((char*)data)[pos++] = *label++;
        ((char*)data)[pos++] = 0;
    }
    b[1] = (pos + 3) & ~3u;
    return 2 + b[1] / 4;
}

static u32 assemble(u32* b, const u32* words) {
    const int vertex = words[0] == 0x10040;
    b[0] = 0x43425844; // DXBC, zero digest for the owned synthetic container
    b[5] = 1;
    b[7] = 3;
    u32 pos = 11;
    b[8] = pos * 4;
    pos += add_signature(b+pos,0x4e475349,vertex?vs_inputs:ps_inputs,vertex?2:1);
    b[9] = pos * 4;
    pos += add_signature(b+pos,0x4e47534f,vertex?vs_outputs:ps_outputs,vertex?2:1);
    b[10] = pos * 4;
    b[pos++] = 0x52444853; // SHDR
    b[pos++] = words[1] * 4;
    for (u32 i = 0; i < words[1]; ++i) b[pos++] = words[i];
    b[6] = 4 * pos;
    return b[6];
}

static int verify(mapping* map, u32 pass) {
    const u32 left = pass ? 12 : 8, top = pass ? 16 : 6;
    u32 covered = 0;
    for (u32 y = 0; y < 48; ++y) {
        const u32* row = (const u32*)((u8*)map->data + y * map->row);
        for (u32 x = 0; x < 64; ++x) {
            u32 expected = 0xff000000;
            if (x >= left && y >= top) {
                // Pixel-center barycentrics. With 32x24 viewports no sample
                // center lies exactly on the diagonal edge.
                u32 u = 2 * (x - left) + 1, v = 2 * (y - top) + 1;
                if (3 * u + 4 * v < 192) {
                    ++covered;
                    u32 x8 = (u * 255 + 32) / 64;
                    u32 y8 = (v * 255 + 24) / 48;
                    expected = pass ? 0xffff0000 : 0xff0000ff | (y8 << 8) | (x8 << 16);
                }
            }
            if (row[x] != expected) return 0;
        }
    }
    return covered == 384;
}

u32 entry(void) {
    static u32 vertex[128], pixel[2][128];
    static const float points[][8] = {
        {0,0,0,0, 0,0,0,0}, // draw starts at vertex 1
        {-1,1,0.5f,1, 0,0,1,1}, {1,1,0.5f,1, 1,0,1,1}, {-1,-1,0.5f,1, 0,1,1,1}
    };
    static const buffer buf = {sizeof(points),1,1,0,0,0};
    static const initial init = {points,0,0};
    static const element elements[] = {{"POSITION",0,2,0,0,0,0},{"COLOR",0,2,0,16,0,0}};
    static const viewport windows[] = {{8,6,32,24,0,1},{12,16,32,24,0,1}};
    static const texture color = {64,48,1,1,28,1,0,0,0x20,0,0};
    static const texture staging = {64,48,1,1,28,1,0,3,0,0x20000,0};
    static const float black[] = {0,0,0,1};
    object *d,*c,*vb,*layout,*v,*p[2],*rt,*view,*stage,*bad;
    if (D3D11CreateDevice(0,1,0,0,0,0,7,&d,0,&c)) return 11;
    u32 n = assemble(vertex,vs);
    shader_fn vertex_shader = F(d,12,shader_fn);
    shader_fn pixel_shader = F(d,15,shader_fn);
    if (vertex_shader(d,vertex,n-4,0,&bad) == 0 || bad) return 12;
    if (vertex_shader(d,vertex,n,0,&v) || !v) return 13;
    if (F(d,11,layout_fn)(d,elements,2,vertex,n,&layout) || !layout) return 14;
    if (F(d,3,create_fn)(d,&buf,&init,&vb) || !vb) return 15;
    n = assemble(pixel[0],ps_swizzle);
    u32* instruction = pixel[0] + pixel[0][10]/4 + 2 + 8;
    *instruction = 0x050007ff;
    if (pixel_shader(d,pixel[0],n,0,&bad) == 0 || bad) return 16;
    *instruction = 0x05000036;
    if (pixel_shader(d,pixel[0],n,0,&p[0])) return 17;
    n = assemble(pixel[1],ps_mul);
    if (pixel_shader(d,pixel[1],n,0,&p[1])) return 18;
    if (F(d,5,create_fn)(d,&color,0,&rt) || F(d,5,create_fn)(d,&staging,0,&stage) ||
        F(d,9,create_fn)(d,rt,0,&view)) return 19;
    u32 stride = 32, offset = 0;
    F(c,17,ia_fn)(c,layout);
    F(c,18,vb_fn)(c,0,1,&vb,&stride,&offset);
    F(c,24,topology_fn)(c,4);
    F(c,11,bind_fn)(c,v,0,0);
    F(c,33,target_fn)(c,1,&view,0);
    // Bindings retain resources independently of the caller's references.
    if (!DROP(layout) || !DROP(vb) || !DROP(v)) return 20;
    for (u32 pass = 0; pass < 2; ++pass) {
        F(c,9,bind_fn)(c,p[pass],0,0);
        F(c,44,viewport_fn)(c,1,&windows[pass]);
        F(c,50,clear_fn)(c,view,black);
        F(c,13,draw_fn)(c,3,1);
        F(c,47,copy_fn)(c,stage,rt);
        mapping map;
        if (F(c,14,map_fn)(c,stage,0,1,0,&map) || !verify(&map,pass)) return 21 + pass;
        F(c,15,unmap_fn)(c,stage,0);
    }
    F(c,110,reset_fn)(c);
    if (DROP(p[0]) || DROP(p[1]) || DROP(view) || DROP(stage) || DROP(rt) || DROP(c) || DROP(d)) return 23;
    return PRINT("DXBC triangle verified 768 covered samples across 6144 pixels\n") ? 0 : 24;
}
