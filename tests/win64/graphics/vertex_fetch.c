// Vertex-ID fetch drives a fullscreen triangle. A vertex shader reads
// displacements and a mipmapped scalar texture from independent slots.
// The pixel shader either presents the scalar or uses it as a palette UV.
#include "quad.h"
int _fltused;

typedef struct {
    u32 magic,digest[4],version,size,parts,offset[3];
    u32 isgn,ilen; signature input;
    u32 osgn,olen; signature output;
    u32 shdr,slen,words[80];
} vs_code;
typedef void (*draw)(object*,u32,u32);
typedef void (*update)(object*,object*,u32,const void*,const void*,u32,u32);
typedef void (*uav_set)(object*,u32,u32,object**,const u32*);
typedef struct { u32 format,dimension,mip,first,count; } rtv;
#define SET(slot,n,p) SLOT(set,context,slot)(context,n,1,p)
#define COUNT(...) (2+sizeof((u32[]){__VA_ARGS__})/4)
#define VS(...) {HEADER(COUNT(__VA_ARGS__)), \
    {1,8,{{56,0,6,1,0,0x101}},"SV_VertexID"}, \
    OUTPUT,{2,8,{{56,0,1,3,0,15},{72,0,0,3,1,15}},"SV_Position","TEXCOORD"}, \
    0x52444853,4*COUNT(__VA_ARGS__),{0x10040,COUNT(__VA_ARGS__),__VA_ARGS__}}
#define POSITION \
    0x04000059,0x208e46,3,1, \
    0x04001858,0x107000,0,0x5555, 0x04001858,0x107000,2,0x5555, \
    0x04000060,0x101012,0,6, 0x04000067,0x1020f2,0,1, 0x03000065,0x1020f2,1, \
    0x02000068,1, 0x05000036,0x1000f2,0,0x4001,0, \
    0x05000036,0x100012,0,0x10100a,0, \
    0x0700002d,0x1020f2,0,0x100e46,0,0x107e46,0
// UV=(1.375, .375) wraps horizontally at the VS sampler. A PS
// sampler using the same numeric slot clamps at the texture boundary.
#define UV 0x1020f2,1,0x4002,0x3fb00000,0x3ec00000,0,0,0x107e46,2,0x106000,1
#define SAMPLED 0x0300005a,0x106000,1,POSITION
static const vs_code pick=VS(SAMPLED,0x0f000048,UV,0x20800a,3,0,0x0100003e);
static const vs_code implicit=VS(SAMPLED,0x0c000045,UV,0x0100003e);
static const vs_code fetch=VS(POSITION,0x0800002d,0x1020f2,1,0x208e46,3,0,0x107e46,2,0x0100003e);
static const program show={
    HEADER(14),{1,8,{{56,0,0,3,1,0xf0f}},"TEXCOORD"},
    OUTPUT,{1,8,{{56,0,64,3,0,15}},"SV_Target"},
    0x52444853,56,{0x40,14,0x03001062,0x1010f2,1,0x03000065,0x1020f2,0,
                   0x05000036,0x1020f2,0,0x101e46,1,0x0100003e}
};
#define MAKE_VS(code,out) SLOT(shader,device,12)(device,&code.magic,code.size,0,&out)
static const float vertices_by_id[3][4]={{-1,1,.5f,1},{3,1,.5f,1},{-1,-3,.5f,1}};
static const u32 table[2]={0xff00ffff,0xffffff00};
static const u8 level0[64]={0},level1[16]={1,2,3,4,5,64,7,8},level2[4]={192,10,11,12},level3[1]={224};
static const initial mip_data[]={{level0,8},{level1,4},{level2,2},{level3,1}};
static const initial points={vertices_by_id,48},colors={table,8};
static const texture positions={3,1,1,1,2,1,0,1,8},palette_desc={2,1,1,1,28,1,0,0,0x88};
static const texture source_desc={8,8,4,1,61,1,0,0,0x28};
static const texture target_desc={8,8,1,1,28,1,0,0,0x20};
static const texture stage_desc={8,8,1,1,28,1,0,3,0,0x20000};
static const srv range={61,4,1,2};
static const rtv first={61,4,0},second={61,4,1};
static const buffer cb_desc={16,0,4};
static const sampler repeat={0,1,3,3,0,1,1,{0},0,16},clamp={0,3,3,3,0,1,1,{0},0,16};
static const viewport port={0,0,8,8,0,1};
static const float magenta[]={1,0,1,1};
static const float zero[4]={0},one[4]={1},last[4]={3},beyond[4]={9};
static const u32 address[4]={1,1},out_x[4]={4,1},out_mip[4]={0,0,0,2};
static object *device,*context,*sample_vs,*load_vs,*color_ps,*lookup_ps,*other,*cb,*point,*edge;
static object *mesh,*data,*palette,*rt,*back,*target_view,*pos,*whole,*part,*lut,*write_view;
static object *outside,*inside,*none;

static int get_slot(u32 api,u32 slot,object* expected) {
    object* value=rt;
    SET(api,slot,&value);
    return value==expected && (!value || DROP(value));
}

static int render(object* vs,object* ps,object* view,const void* constant,u32 expected) {
    SLOT(update,context,48)(context,cb,0,0,constant,0,0);
    SLOT(bind,context,11)(context,vs,0,0);
    SLOT(bind,context,9)(context,ps,0,0);
    SET(25,2,&view);
    SLOT(clear,context,50)(context,target_view,magenta);
    SLOT(draw,context,13)(context,3,5); // SV_VertexID starts from zero
    SLOT(copy,context,47)(context,back,rt);
    mapping m;
    if (SLOT(map_fn,context,14)(context,back,0,1,0,&m) || !m.data || m.row<32) return 0;
    for (u32 y=0;y<8;++y) {
        const u32* row=(const u32*)((u8*)m.data+y*m.row);
        for (u32 x=0;x<8;++x) if (row[x]!=expected) return 0;
    }
    SLOT(unmap,context,15)(context,back,0);
    return 1;
}

int entry(u32 test) {
    if (D3D11CreateDevice(0,1,0,0,0,0,7,&device,0,&context)) return 1;
    if (MAKE_VS(pick,sample_vs) || MAKE_VS(fetch,load_vs)) return 2;
    if (!MAKE_VS(implicit,other) || other) return 3;
    if (SLOT(shader,device,15)(device,&show.magic,show.size,0,&color_ps) ||
        SLOT(shader,device,15)(device,&pixel.magic,pixel.size,0,&lookup_ps)) return 4;
    if (TEXTURE(positions,&points,mesh) || TEXTURE(source_desc,mip_data,data) ||
        TEXTURE(palette_desc,&colors,palette) || TEXTURE(target_desc,0,rt) || TEXTURE(stage_desc,0,back)) return 5;
    if (SRV(mesh,0,pos) || SRV(data,0,whole) || SRV(data,&range,part) || SRV(palette,0,lut) ||
        SLOT(make,device,8)(device,palette,0,&write_view) ||
        SLOT(make,device,9)(device,rt,0,&target_view) ||
        SLOT(make,device,9)(device,data,&first,&outside) || SLOT(make,device,9)(device,data,&second,&inside)) return 6;
    if (SLOT(make,device,3)(device,&cb_desc,0,&cb) || SAMPLER(&repeat,point) || SAMPLER(&clamp,edge)) return 7;
    SET(25,0,&pos);
    SET(25,2,&part);
    SET(26,1,&point);
    SET(8,2,&lut);
    SET(10,1,&edge);
    SET(7,3,&cb);
    // Verify the full API slot range even for bindings this shader does
    // not consume. Each returned interface has a caller-owned reference.
    SET(25,127,&part);
    SET(26,15,&point);
    SET(7,13,&cb);
    if (!get_slot(84,127,part) || !get_slot(85,15,point) || !get_slot(72,13,cb)) return 8;
    if (!get_slot(84,0,pos) || !get_slot(84,2,part) || !get_slot(85,1,point) ||
        !get_slot(73,2,lut) || !get_slot(75,1,edge)) return 8;
    SLOT(target,context,33)(context,1,&outside,0);
    if (!get_slot(84,2,part)) return 9;
    SLOT(target,context,33)(context,1,&inside,0);
    if (!get_slot(84,2,0) || !get_slot(84,127,0) || !get_slot(73,2,lut)) return 10;
    SET(25,2,&part);
    if (!get_slot(84,2,0)) return 11;
    SLOT(target,context,33)(context,1,&target_view,0);
    SET(25,2,&lut);
    SLOT(uav_set,context,68)(context,0,1,&write_view,0);
    if (!get_slot(84,2,0) || !get_slot(73,2,0)) return 12;
    SLOT(uav_set,context,68)(context,0,1,&none,0);
    SET(8,2,&lut);
    SET(25,2,&part);
    SLOT(set_viewport,context,44)(context,1,&port);
    SLOT(topology,context,24)(context,4);
    if (test) {
        SLOT(bind,context,11)(context,sample_vs,0,0);
        SLOT(bind,context,9)(context,color_ps,0,0);
        if (test<=2 && !invalid_sample_texture(device,context,25,2,test==1)) return 13;
        if (test==3) SET(25,128,&part);
        if (test==4) SET(26,16,&point);
        if (test==5) SET(7,14,&cb);
        SLOT(draw,context,13)(context,3,5);
        return 13;
    }
    if (!render(sample_vs,color_ps,part,zero,0xff000040) ||
        !render(sample_vs,color_ps,part,one,0xff0000c0) ||
        !render(sample_vs,color_ps,part,beyond,0xff0000c0) ||
        !render(sample_vs,color_ps,whole,last,0xff0000e0)) return 14;
    if (!render(sample_vs,lookup_ps,part,zero,table[0]) ||
        !render(sample_vs,lookup_ps,part,one,table[1])) return 15;
    if (!render(load_vs,color_ps,part,address,0xff000040) ||
        !render(load_vs,color_ps,part,out_x,0xff000000) ||
        !render(load_vs,color_ps,part,out_mip,0xff000000) ||
        !render(load_vs,color_ps,0,address,0)) return 16;
    SLOT(reset,context,110)(context);
    if (!get_slot(84,0,0) || !get_slot(85,1,0) || !get_slot(85,15,0) || !get_slot(72,13,0))
        return 17;
    if (DROP(sample_vs) || DROP(load_vs) || DROP(color_ps) || DROP(lookup_ps) ||
        DROP(point) || DROP(edge) || DROP(cb) || DROP(pos) || DROP(part) || DROP(whole) ||
        DROP(lut) || DROP(write_view) || DROP(outside) || DROP(inside) || DROP(target_view) ||
        DROP(mesh) || DROP(data) || DROP(palette) || DROP(rt) || DROP(back) ||
        DROP(context) || DROP(device)) return 18;
    return PRINT("DXBC vertex fetch verified 640 pixels and independent slots\n") ? 0 : 19;
}
