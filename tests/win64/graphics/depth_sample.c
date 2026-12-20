// One R32_TYPELESS allocation, a D32_FLOAT DSV and an R32_FLOAT SRV.
// Sample and Load must each supply (depth, 0, 0, 1), including after
// switching the same shader between depth and ordinary float textures.
#include "quad.h"
int _fltused;

typedef void (*clear_z)(object*,object*,u32,float,u8);
typedef void (*get_resource)(object*,object**);
typedef u32 (*check_format)(object*,u32,u32*);
#define DSV(desc,out) SLOT(make,device,10)(device,image,desc,&out)
#define OUTPUT_TO(z) SLOT(target,context,33)(context,1,&rtv,z)
#define SET(api,value) SLOT(set,context,api)(context,2,1,&value)
#define DRAW() SLOT(indexed,context,12)(context,6,1,1)
#define CLEAR(z) SLOT(clear_z,context,53)(context,dsv,1,z,0)
#define USE(shader) SLOT(bind,context,9)(context,shader,0,0)
#define PORT(v) SLOT(set_viewport,context,44)(context,1,&v)
static const program paint={
    HEADER(14),{1,8,{{56,0,0,3,1,0xf0f}},"TEXCOORD"},
    OUTPUT,{1,8,{{56,0,64,3,0,15}},"SV_Target"},
    0x52444853,56,{
        0x40,14,0x03001062,0x1010f2,1,0x03000065,0x1020f2,0,
        0x05000036,0x1020f2,0,0x101e46,1,0x0100003e
    }
};
static const program fetch={
    HEADER(33),{1,8,{{56,0,1,3,0,0x30f}},"SV_Position"},
    OUTPUT,{1,8,{{56,0,64,3,0,15}},"SV_Target"},
    0x52444853,132,{
        0x40,33,0x04001858,0x107000,2,0x5555,0x04002064,0x101032,0,1,
        0x03000065,0x1020f2,0,0x02000068,1,0x0500001c,0x100032,0,0x101e46,0,
        0x05000036,0x1000c2,0,0x4001,0,0x0700002d,0x1020f2,0,0x100e46,0,0x107e46,2,0x0100003e
    }
};

static const texture typeless={8,8,1,1,39,1,0,0,0x48};
static const texture target_desc={8,8,1,1,2,1,0,0,0x20};
static const texture stage_desc={8,8,1,1,2,1,0,3,0,0x20000};
static const texture ordinary={8,8,1,1,41,1,0,1,8};
static const u32 depth_desc[]={40,3,0,0,0,0},wrong_dsv[]={41,3,0,0,0,0};
static const srv sample_desc={41,4,0,1},depth_srv={40,4,0,1},parent_srv={39,4,0,1};
static const sampler nearest={0,3,3,3,0,1,1,{0},0,16};
static const viewport left={0,0,4,8,0,1},full={0,0,8,8,0,1};
static object *device,*context,*rt,*back,*rtv,*image,*dsv,*view,*other;
static object *ps,*load,*writer;
static u32 values[64];

static int check_views(void) {
    u32 flags=0;
    if (SLOT(check_format,device,29)(device,39,&flags) || (flags&0x100020)!=0x100020) return 0;
    if (!DSV(0,other) || other || !DSV(wrong_dsv,other) || other ||
        !SRV(image,0,other) || other || !SRV(image,&depth_srv,other) || other ||
        !SRV(image,&parent_srv,other) || other) return 0;
    if (DSV(depth_desc,dsv) || SRV(image,&sample_desc,view)) return 0;
    u32 d[6];
    SLOT(describe,dsv,8)(dsv,d);
    if (d[0]!=40 || d[1]!=3 || d[2] || d[3]) return 0;
    SLOT(describe,view,8)(view,d);
    if (d[0]!=41 || d[1]!=4 || d[2] || d[3]!=1) return 0;
    SLOT(get_resource,view,7)(view,&other);
    if (other!=image || !DROP(other)) return 0;
    SLOT(get_resource,dsv,7)(dsv,&other);
    return other==image && DROP(other);
}

static int conflicts(void) {
    // Binding the writeable depth view removes all overlapping SRVs.
    // Attempts to bind an overlapping SRV afterwards yield NULL too.
    static const u32 put[]={25,8,67},get[]={84,73,105};
    for (u32 i=0;i<3;++i) {
        SET(put[i],view); SET(get[i],other);
        if (other!=view || !DROP(other)) return 0;
    }
    OUTPUT_TO(dsv);
    for (u32 i=0;i<3;++i) {
        SET(get[i],other);
        if (other) return 0;
        SET(put[i],view); SET(get[i],other);
        if (other) return 0;
    }
    return 1;
}

static int pixels(object* source,object* shader,u32 left_bits,u32 right_bits) {
    SET(8,source);
    USE(shader);
    DRAW();
    SLOT(copy,context,47)(context,back,rt);
    mapping m;
    if (SLOT(map_fn,context,14)(context,back,0,1,0,&m) || !m.data || m.row<128) return 0;
    for (u32 y=0;y<8;++y) {
        const u32* row=(const u32*)((u8*)m.data+y*m.row);
        for (u32 x=0;x<8;++x,row+=4)
            if (row[0]!=(x<4 ? left_bits : right_bits) || row[1] || row[2] || row[3]!=0x3f800000) return 0;
    }
    SLOT(unmap,context,15)(context,back,0);
    return 1;
}

int entry(void) {
    if (D3D11CreateDevice(0,1,0,0,0,0,7,&device,0,&context)) return 1;
    if (TEXTURE(typeless,0,image)) return 2;
    if (!check_views()) return 3;
    object *vb,*ib,*vs,*inputs,*point,*value_image,*value_view;
    if (BUFFER(vdesc,vdata,vb) || BUFFER(i16,data16,ib) || SAMPLER(&nearest,point) ||
        SLOT(shader,device,12)(device,&vertex.magic,vertex.size,0,&vs) ||
        SLOT(make_layout,device,11)(device,layout,2,&vertex.magic,vertex.size,&inputs) ||
        SLOT(shader,device,15)(device,&paint.magic,paint.size,0,&writer) ||
        SLOT(shader,device,15)(device,&pixel.magic,pixel.size,0,&ps) ||
        SLOT(shader,device,15)(device,&fetch.magic,fetch.size,0,&load)) return 4;
    for (u32 i=0;i<64;++i) values[i]=0x3f200000; // 0.625
    initial value={values,32};
    if (TEXTURE(target_desc,0,rt) || TEXTURE(stage_desc,0,back) ||
        TEXTURE(ordinary,&value,value_image) || SRV(value_image,0,value_view) ||
        SLOT(make,device,9)(device,rt,0,&rtv)) return 5;
    u32 stride=32,offset=0;
    SLOT(ia,context,17)(context,inputs);
    SLOT(vertex_buffer,context,18)(context,0,1,&vb,&stride,&offset);
    SLOT(index_buffer,context,19)(context,ib,57,2);
    SLOT(topology,context,24)(context,4);
    SLOT(bind,context,11)(context,vs,0,0);
    SLOT(set,context,10)(context,1,1,&point);
    if (!conflicts()) return 6;
    CLEAR(.75f);
    PORT(left);
    USE(writer);
    DRAW(); // .5 passes default LESS on the left four columns only
    OUTPUT_TO(0);
    PORT(full);
    if (!pixels(view,ps,0x3f000000,0x3f400000) || !pixels(view,load,0x3f000000,0x3f400000)) return 7;
    if (!pixels(value_view,ps,0x3f200000,0x3f200000) ||
        !pixels(value_view,load,0x3f200000,0x3f200000)) return 8;
    CLEAR(.25f);
    if (!pixels(view,ps,0x3e800000,0x3e800000) || !pixels(view,load,0x3e800000,0x3e800000)) return 9;
    SLOT(reset,context,110)(context);
    if (DROP(vb) || DROP(ib) || DROP(inputs) || DROP(vs) || DROP(ps) || DROP(point) ||
        DROP(value_view) || DROP(value_image) || DROP(writer) || DROP(load) || DROP(dsv) ||
        DROP(view) || DROP(image) || DROP(rtv) || DROP(rt) || DROP(back) || DROP(context) || DROP(device)) return 10;
    return PRINT("DXGI depth sampling verified 384 float4s\n") ? 0 : 11;
}
