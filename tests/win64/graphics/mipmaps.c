// Original SM4 sample_l shaders. Exercise the array and mip axes separately,
// including a partial SRV with a nonzero base on both axes.
#include "quad.h"
int _fltused;

typedef struct { u32 left,top,front,right,bottom,back; } box;
typedef void (*update)(object*,object*,u32,const box*,const void*,u32,u32);
typedef void (*generate)(object*,object*);
typedef struct { u32 format,dimension,mip,first,count; } rtv_desc;
typedef struct { u32 format,dimension,first,levels,slice,layers; } array_srv;
_Static_assert(sizeof(array_srv)==24 && sizeof(rtv_desc)==20,"D3D11 view sizes");
#define UPDATE(dst,n,box,data,row) SLOT(update,context,48)(context,dst,n,box,data,row,0)
#define MIPS(view) SLOT(generate,context,54)(context,view)
#define MAP(dst,n,m) SLOT(map_fn,context,14)(context,dst,n,1,0,m)
#define UNMAP(dst,n) SLOT(unmap,context,15)(context,dst,n)
#define COPY(dst,src) SLOT(copy,context,47)(context,dst,src)
#define SET(i,n,p) SLOT(set,context,i)(context,n,1,p)

static program sample_level={
    HEADER(30),{0,8,{{0}},"",""},
    OUTPUT,{1,8,{{56,0,64,3,0,15}},"SV_Target"},
    0x52444853,120,{
        0x40,30,
        0x0300005a,0x106000,1,
        0x04004058,0x107000,2,0x5555,  // dcl_resource_texture2darray t2
        0x04000059,0x208e46,3,1,       // dcl_constantbuffer cb3[1]
        0x03000065,0x1020f2,0,
        0x0d000048,0x1020f2,0,0x208e46,3,0,0x107e46,2,0x106000,1,0x20803a,3,0,
        0x0100003e
    }
};
static const texture array_desc={8,4,0,3,28,1,0,0,0x28,0,1};
static const texture read_desc={8,4,4,3,28,1,0,3,0,0x20000};
static const texture image_desc={8,4,4,1,28,1,0,1,8};
static const texture target_desc={16,16,1,1,28,1,0,0,0x20};
static const texture stage_desc={16,16,1,1,28,1,0,3,0,0x20000};
static const texture too_many={8,4,5,1,28,1,0,0,8},bad_auto={8,4,0,1,28,1,0,0,8,0,1};
static const buffer cb_desc={16,0,4};
static const array_srv subset={28,5,1,2,1,2},regen={28,5,1,~0u,1,1};
static const array_srv simple={28,4,1,~0u,0,0};
static const array_srv malformed[]={
    {28,5,4,1,1,1},{28,5,1,4,0,1},{28,5,0,1,3,1},
    {28,5,0,1,2,2},{28,5,0,1,0,0},{28,4,0,4,0,0}
};
static const rtv_desc slice={28,5,2,0,1};
static const sampler point={0,3,3,3,0,1,1,{0},0,16};
static const sampler linear={0x15,3,3,3,0,1,1,{0},0,16};
static const sampler clamp_one={0,3,3,3,0,1,1,{0},1,1};
static const viewport port={0,0,16,16,0,1};
static const box beyond={0,0,0,3,1,1};
static const float yellow[]={1,1,0,1};
static u32 rows[12][4][11];
static initial data[12];
static object *device,*context,*vb,*ib,*vs,*ps,*array_ps,*layout_obj,*coordinates;
static object *layers,*audit,*image,*rt,*stage,*rtv,*slice_rtv,*full,*part,*range,*flat;
static object *nearest,*blend,*limited,*other;

static u32 shade(u32 layer,u32 level) {
    return 0xff000000u|(0x20+level*0x20)|((0x40+layer*0x30)<<8)|((layer*0x20+level*0x10)<<16);
}

static int render(object* shader,object* view,object* sampler,float layer,float level,u32 expected) {
    float uv[4]={.5f,.5f,layer,level};
    UPDATE(coordinates,0,0,uv,0);
    SLOT(bind,context,9)(context,shader,0,0);
    SET(8,2,&view);
    SET(10,1,&sampler);
    SLOT(indexed,context,12)(context,6,1,1);
    COPY(stage,rt);
    mapping m;
    if (MAP(stage,0,&m) || !m.data || m.row<16*4) return 0;
    for (u32 y=0;y<16;++y) {
        const u32* row=(const u32*)((u8*)m.data+y*m.row);
        for (u32 x=0;x<16;++x) if (row[x]!=expected) return 0;
    }
    UNMAP(stage,0);
    return 1;
}

static int verify_layers(void) {
    mapping all[12],tmp;
    COPY(audit,layers);
    if (!MAP(audit,12,&tmp)) return 0;
    for (u32 i=0;i<12;++i)
        if (MAP(audit,i,&all[i]) || !all[i].data || all[i].row<(8u>>(i%4))*4 ||
            !MAP(audit,i,&tmp)) return 0;
    // 3 slices * (32 + 8 + 2 + 1) texels. Generation on one restricted
    // view must preserve all surrounding mips, including another RTV.
    for (u32 i=0;i<12;++i) {
        u32 level=i%4,layer=i/4;
        u32 expected=shade(layer,layer==1 && level>1 ? 1 : level);
        if (!layer && level==2) expected=0xff00ffff;
        for (u32 y=0;y<(level<3 ? 4u>>level : 1);++y) {
            const u32* row=(const u32*)((u8*)all[i].data+y*all[i].row);
            for (u32 x=0;x<(8u>>level);++x) if (row[x]!=expected) return 0;
        }
    }
    for (u32 i=12;i>0;--i) UNMAP(audit,i-1);
    return 1;
}

int entry(u32 test) {
    if (D3D11CreateDevice(0,1,0,0,0,0,7,&device,0,&context)) return 1;
    if (TEXTURE(array_desc,0,layers)) return 2;
    texture described;
    SLOT(describe,layers,10)(layers,&described);
    if (described.mips!=4 || described.layers!=3 || described.misc!=1 ||
        !TEXTURE(too_many,0,other) || other || !TEXTURE(bad_auto,0,other) || other) return 3;
    for (u32 i=0;i<12;++i) {
        u32 width=8u>>(i%4);
        for (u32 y=0;y<4;++y) for (u32 x=0;x<11;++x)
            rows[i][y][x]=x<width ? shade(i/4,i%4) : 0xffff00ff;
        data[i].data=rows[i]; data[i].pitch=44;
        UPDATE(layers,i,0,rows[i],44);
    }
    data[2].pitch=7;
    if (!TEXTURE(image_desc,data,other) || other) return 4;
    data[2].pitch=44;
    if (TEXTURE(image_desc,data,image) || TEXTURE(read_desc,0,audit) ||
        TEXTURE(target_desc,0,rt) || TEXTURE(stage_desc,0,stage)) return 5;
    for (u32 i=0;i<sizeof(malformed)/sizeof(*malformed);++i)
        if (!SRV(layers,malformed+i,other) || other) return 6;
    if (SRV(layers,0,full) || SRV(layers,&subset,part) ||
        SRV(layers,&regen,range) || SRV(image,&simple,flat)) return 7;
    array_srv got;
    SLOT(describe,full,8)(full,&got);
    if (got.dimension!=5 || got.first || got.levels!=4 || got.slice || got.layers!=3) return 8;
    SLOT(describe,range,8)(range,&got);
    if (got.first!=1 || got.levels!=3 || got.slice!=1 || got.layers!=1) return 9;
    if (SLOT(make,device,9)(device,layers,&slice,&slice_rtv) ||
        SLOT(make,device,9)(device,rt,0,&rtv)) return 10;
    if (SLOT(shader,device,12)(device,&vertex.magic,vertex.size,0,&vs) ||
        SLOT(make_layout,device,11)(device,layout,2,&vertex.magic,vertex.size,&layout_obj)) return 11;
    shader make_pixel=SLOT(shader,device,15);
    if (make_pixel(device,&sample_level.magic,sample_level.size,0,&array_ps)) return 12;
    sample_level.words[5]=0x04001858; // dcl_resource_texture2d
    if (make_pixel(device,&sample_level.magic,sample_level.size,0,&ps)) return 13;
    sample_level.words[26]=0x20803f; // invalid scalar LOD operand
    if (!make_pixel(device,&sample_level.magic,sample_level.size,0,&other) || other) return 14;
    if (BUFFER(vdesc,vdata,vb) || BUFFER(i16,data16,ib) ||
        SLOT(make,device,3)(device,&cb_desc,0,&coordinates) ||
        SAMPLER(&point,nearest) || SAMPLER(&linear,blend) || SAMPLER(&clamp_one,limited)) return 15;
    u32 stride=32,offset=0;
    SLOT(ia,context,17)(context,layout_obj);
    SLOT(vertex_buffer,context,18)(context,0,1,&vb,&stride,&offset);
    SLOT(index_buffer,context,19)(context,ib,57,2);
    SLOT(topology,context,24)(context,4);
    SLOT(bind,context,11)(context,vs,0,0);
    SLOT(set_viewport,context,44)(context,1,&port);
    SLOT(target,context,33)(context,1,&rtv,0);
    SET(16,3,&coordinates);
    MIPS(flat); // No generate-mips flag. Must not submit a blit.
    if (test==1) render(array_ps,flat,nearest,0,0,0);
    if (test==2) UPDATE(layers,12,0,rows[0],44);
    if (test==3) UPDATE(layers,6,0,rows[0],7);
    if (test==4) UPDATE(layers,6,&beyond,rows[0],44);
    if (test) return 16;
    if (!render(array_ps,full,nearest,1,0,shade(1,0)) ||
        !render(array_ps,part,nearest,1,0,shade(2,1))) return 17;
    if (!render(array_ps,part,blend,0,.5f,shade(1,1)+0x080010) ||
        !render(array_ps,part,nearest,1,12,shade(2,2))) return 18;
    if (!render(ps,flat,nearest,0,1,shade(0,2)) ||
        !render(ps,flat,limited,0,0,shade(0,2))) return 19;
    // A view of layer 0 mip 2 may coexist with a read of layers 1..2.
    // Overlap in either binding order must instead null the shader input.
    rtv_desc observed;
    SLOT(describe,slice_rtv,8)(slice_rtv,&observed);
    if (observed.format!=28 || observed.dimension!=5 || observed.first ||
        observed.count!=1 || observed.mip!=2) return 24;
    SET(8,2,&part);
    SLOT(target,context,33)(context,1,&slice_rtv,0);
    SET(73,2,&other);
    if (other!=part || !DROP(other)) return 25;
    SET(8,2,&full);
    SET(73,2,&other);
    if (other) return 26;
    SLOT(target,context,33)(context,1,&rtv,0);
    SET(8,2,&full);
    SLOT(target,context,33)(context,1,&slice_rtv,0);
    SET(73,2,&other);
    if (other) return 27;
    SLOT(target,context,33)(context,1,&rtv,0);
    SLOT(clear,context,50)(context,slice_rtv,yellow);
    MIPS(range);
    if (!render(array_ps,full,nearest,1,3,shade(1,1)) ||
        !render(array_ps,full,nearest,2,3,shade(2,3))) return 20;
    if (!verify_layers()) return 21;
    SLOT(reset,context,110)(context);
    if (DROP(vb) || DROP(ib) || DROP(coordinates) || DROP(layout_obj) || DROP(vs) || DROP(ps) ||
        DROP(array_ps) || DROP(nearest) || DROP(blend) || DROP(limited) || DROP(rtv) || DROP(rt) ||
        DROP(stage) || DROP(slice_rtv) || DROP(full) || DROP(part) || DROP(range) || DROP(flat) ||
        DROP(layers) || DROP(image) || DROP(audit) || DROP(context) || DROP(device)) return 22;
    return PRINT("D3D11 mip arrays verified 2177 pixels\n") ? 0 : 23;
}
