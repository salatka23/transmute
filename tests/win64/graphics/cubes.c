// Independently generated D3D11 cube maps, array views and explicit LOD.
// The position in each source face is recoverable from the sampled color.
#include "quad.h"
int _fltused;

typedef void (*update)(object*,object*,u32,const void*,const void*,u32,u32);
typedef void (*resource)(object*,object**);
typedef u32 (*check_format)(object*,u32,u32*);
typedef struct { u32 format,dimension,mip,levels,first,count; } view;
_Static_assert(sizeof(view)==24,"D3D11 SRV");
#define SET(slot,n,p) SLOT(set,context,slot)(context,n,1,p)
#define UPDATE(dst,data) SLOT(update,context,48)(context,dst,0,0,data,0,0)
#define PS(code,out) SLOT(shader,device,15)(device,&code.magic,code.size,0,&out)

static program sample_cube_array={
    HEADER(32),{1,8,{{56,0,0,3,1,0xf0f}},"TEXCOORD"},
    OUTPUT,{1,8,{{56,0,64,3,0,15}},"SV_Target"},
    0x58454853,128,{
        0x50,32,
        0x0300005a,0x106000,1,
        0x04005058,0x107000,2,0x5555,  // dcl_resource_texturecubearray t2
        0x04000059,0x208e46,3,1,       // dcl_constantbuffer cb3[1]
        0x03001062,0x1010f2,1,0x03000065,0x1020f2,0,
        0x0c000048,0x1020f2,0,0x101e46,1,0x107e46,2,0x106000,1,0x20800a,3,0,
        0x0100003e
    }
};
static const texture images={4,4,0,12,28,1,0,1,8,0,4};
static const texture target_desc={4,4,1,1,28,1,0,0,0x20};
static const texture read_desc={4,4,1,1,28,1,0,3,0,0x20000};
static const buffer positions={sizeof(vertices),0,1},lod_desc={16,0,4};
static const sampler lod_blend={1,3,3,3,0,1,1,{0},0,16};
static const viewport port={0,0,4,4,0,1};
static const view first_cube={28,9,0,~0u};
static const view second_tail={28,10,1,~0u,6,~0u};
static const view second_faces={28,5,0,1,6,6};
static const view invalid_views[]={
    {28,9,3,1}, {28,10,0,3,6,2}, {28,10,0,3,1,1}, {28,10,0,3,6,0},
    {28,10,0,3,12,1}, {28,10,0,3,6,0x80000001u}, {28,10,0,4,0,1}, {28,4,0,3}
};
static u32 rows[36][4][5];
static initial supplied[36];
static object *device,*context,*vb,*ib,*vs,*ps,*array_ps,*flat_ps,*inputs,*point,*lod;
static object *whole,*first,*tail,*faces,*rt,*back,*rtv,*image,*one,*single,*other;

static u32 color(u32 layer,u32 level,u32 x,u32 y) {
    return 0xff000000u|(12+layer*16)|((8+x*12+level*48)<<8)|((8+y*12+level*48)<<16);
}

static int description(object* obj,u32 dimension,u32 mip,u32 levels,u32 first_layer,u32 count) {
    view result;
    SLOT(describe,obj,8)(obj,&result);
    return result.format==28 && result.dimension==dimension && result.mip==mip &&
           result.levels==levels && result.first==first_layer && result.count==count;
}

// A D3D cube face's top-left corner has s=t=-1. Generate a direction
// for each corner so interpolation visits the center of each texel.
static int render(object* shader,object* srv_obj,u32 face,float slice,float level,u32 layer,u32 mode) {
    float mesh[5][8]={0};
    for (u32 i=0;i<4;++i) {
        float* v=mesh[i+1];
        float s=(i&1)?1:-1,t=(i&2)?1:-1;
        v[0]=s; v[1]=-t; v[2]=.5f; v[3]=1; v[7]=slice;
        switch (face) {
        case 0: v[4]=1;  v[5]=-t; v[6]=-s; break;
        case 1: v[4]=-1; v[5]=-t; v[6]=s; break;
        case 2: v[4]=s;  v[5]=1;  v[6]=t; break;
        case 3: v[4]=s;  v[5]=-1; v[6]=-t; break;
        case 4: v[4]=s;  v[5]=-t; v[6]=1; break;
        case 5: v[4]=-s; v[5]=-t; v[6]=-1; break;
        }
        if (mode==3) { v[4]=(s+1)*.5f; v[5]=(t+1)*.5f; v[6]=slice; }
    }
    const float constants[4]={level};
    UPDATE(vb,mesh);
    UPDATE(lod,constants);
    SLOT(bind,context,9)(context,shader,0,0);
    SET(8,2,&srv_obj);
    SLOT(indexed,context,12)(context,6,1,1);
    SLOT(copy,context,47)(context,back,rt);
    mapping m;
    if (SLOT(map_fn,context,14)(context,back,0,1,0,&m) || !m.data || m.row<16) return 0;
    for (u32 y=0;y<4;++y) {
        const u32* row=(const u32*)((u8*)m.data+y*m.row);
        for (u32 x=0;x<4;++x) {
            u32 expected=color(layer,0,x,y);
            if (mode==1) {
                // Point in the two spatial axes and halfway between mips
                // one and two. Every channel difference is even.
                const u32 a=color(layer,1,x/2,y/2),b=color(layer,2,0,0);
                expected=(a&b)+((a^b)>>1);
            } else if (mode==2) expected=color(layer,2,0,0);
            if (row[x]!=expected) return 0;
        }
    }
    SLOT(unmap,context,15)(context,back,0);
    return 1;
}

int entry(u32 test) {
    if (D3D11CreateDevice(0,1,0,0,0,0,7,&device,0,&context)) return 1;
    for (u32 i=0;i<36;++i) {
        for (u32 y=0;y<4;++y) for (u32 x=0;x<5;++x)
            rows[i][y][x]=x<4 ? color(i/3,i%3,x,y) : 0xffff00ff;
        supplied[i].data=rows[i]; supplied[i].pitch=20;
    }
    if (TEXTURE(images,supplied,image) || SRV(image,0,whole)) return 2;
    u32 flags;
    if (SLOT(check_format,device,29)(device,28,&flags) || !(flags&0x80) ||
        SLOT(check_format,device,29)(device,71,&flags) || !(flags&0x80)) return 3;
    texture desc=images;
    desc.height=2;
    if (!TEXTURE(desc,supplied,other) || other) return 4;
    desc.height=4; desc.layers=7;
    if (!TEXTURE(desc,supplied,other) || other) return 5;
    desc.layers=6; desc.misc=0;
    if (TEXTURE(desc,supplied,other) || !SRV(other,&first_cube,one) || one || DROP(other)) return 6;
    desc.misc=4;
    if (TEXTURE(desc,supplied,one) || SRV(one,0,single) || !description(single,9,0,3,0,0)) return 7;
    for (u32 i=0;i<sizeof(invalid_views)/sizeof(*invalid_views);++i)
        if (!SRV(image,invalid_views+i,other) || other) return 8;
    if (SRV(image,&first_cube,first) || SRV(image,&second_tail,tail) ||
        SRV(image,&second_faces,faces)) return 9;
    if (!description(whole,10,0,3,0,2) || !description(first,9,0,3,0,0) ||
        !description(tail,10,1,2,6,1) || !description(faces,5,0,1,6,6)) return 10;
    if (DROP(image)!=4 || DROP(one)!=1) return 11;
    SLOT(resource,tail,7)(tail,&other);
    if (other!=image || DROP(other)!=4) return 12;
    if (SLOT(shader,device,12)(device,&vertex.magic,vertex.size,0,&vs) ||
        SLOT(make_layout,device,11)(device,layout,2,&vertex.magic,vertex.size,&inputs)) return 13;
    shader make_pixel=SLOT(shader,device,15);
    pixel.words[5]=0x04003058;
    if (make_pixel(device,&pixel.magic,pixel.size,0,&ps) || PS(sample_cube_array,array_ps)) return 14;
    pixel.words[5]=0x04004058;
    if (make_pixel(device,&pixel.magic,pixel.size,0,&flat_ps)) return 15;
    if (SLOT(make,device,3)(device,&positions,0,&vb) || BUFFER(i16,data16,ib) ||
        SLOT(make,device,3)(device,&lod_desc,0,&lod) || SAMPLER(&lod_blend,point) ||
        TEXTURE(target_desc,0,rt) || TEXTURE(read_desc,0,back) ||
        SLOT(make,device,9)(device,rt,0,&rtv)) return 16;
    u32 stride=32,offset=0;
    SLOT(ia,context,17)(context,inputs);
    SLOT(vertex_buffer,context,18)(context,0,1,&vb,&stride,&offset);
    SLOT(index_buffer,context,19)(context,ib,57,2);
    SLOT(topology,context,24)(context,4);
    SLOT(bind,context,11)(context,vs,0,0);
    SLOT(set_viewport,context,44)(context,1,&port);
    SLOT(target,context,33)(context,1,&rtv,0);
    SET(10,1,&point);
    SET(16,3,&lod);
    if (test==1) render(ps,whole,0,0,0,0,0);
    if (test==2) render(array_ps,faces,0,0,0,0,0);
    if (test==3) render(flat_ps,tail,0,0,0,0,0);
    if (test) return 17;
    for (u32 i=0;i<6;++i) {
        if (!render(ps,i<3?first:single,i,0,0,i,0)) return 18;
        if (!render(array_ps,whole,i,1,0,6+i,0)) return 19;
        if (!render(array_ps,tail,i,0,.5f,6+i,1)) return 20;
        if (!render(array_ps,whole,i,-2,7,i,2)) return 21;
        if (!render(flat_ps,faces,i,(float)i,0,6+i,3)) return 22;
    }
    SLOT(reset,context,110)(context);
    if (DROP(vb) || DROP(ib) || DROP(inputs) || DROP(vs) || DROP(ps) || DROP(flat_ps) || DROP(array_ps) ||
        DROP(point) || DROP(lod) || DROP(single) || DROP(first) || DROP(whole) || DROP(tail) || DROP(faces) ||
        DROP(rtv) || DROP(rt) || DROP(back) || DROP(context) || DROP(device)) return 23;
    return PRINT("DXBC cube views verified 480 pixels across six directions\n") ? 0 : 24;
}
