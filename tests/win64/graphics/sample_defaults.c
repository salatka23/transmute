// PSSetSamplers/VSSetSamplers NULL entries select trilinear clamp.
// SM4 sample and sample_l both return four zeroes for a NULL resource.
// Public specifications and the linear interpolation oracle are in
// sample_defaults.py and the data below. No shader compiler is needed.
#include "quad.h"
int _fltused;

#define SIZE(...) (2+sizeof((const u32[]){__VA_ARGS__})/sizeof(u32))
#define CODE(stage,...) 0x52444853,4*SIZE(__VA_ARGS__),{stage,SIZE(__VA_ARGS__),__VA_ARGS__}
#define INPUT_POS {1,8,{{56,0,0,3,0,0xf0f}},"POSITION"}
#define OUTPUT_POS OUTPUT,{1,8,{{56,0,1,3,0,15}},"SV_Position"}
#define OUTPUT_UV OUTPUT,{2,8,{{56,0,1,3,0,15},{72,0,0,3,1,15}},"SV_Position","TEXCOORD"}
#define OUTPUT_COLOR OUTPUT,{1,8,{{56,0,64,3,0,15}},"SV_Target"}
#define HALF 0x3f000000
#define DECLARE(kind) 0x0300005a,0x106000,15,kind,0x107000,127,0x5555
#define POSITION 0x0300005f,0x1010f2,0,0x04000067,0x1020f2,0,1
#define MOV_POSITION 0x05000036,0x1020f2,0,0x101e46,0
#define COLOR 0x03000065,0x1020f2,0
#define END 0x0100003e
#define SAMPLE_LOD(reg,u,v,lod) 0x0e000048,0x1020f2,reg,0x4002,u,v,0,0,0x107e46,127,0x106000,15,0x4001,lod
#define VS(code) {HEADER(SIZE(code)),INPUT_POS,OUTPUT_UV,CODE(0x10040,code)}
#define PS(...) {HEADER(SIZE(__VA_ARGS__)),{0,8},OUTPUT_COLOR,CODE(0x40,__VA_ARGS__)}
#define BASE POSITION,MOV_POSITION,END
#define VS_SAMPLE(u,v,lod) DECLARE(0x04001858),POSITION,0x03000065,0x1020f2,1,MOV_POSITION,SAMPLE_LOD(1,u,v,lod),END
#define PASS 0x03001062,0x1010f2,1,COLOR,0x05000036,0x1020f2,0,0x101e46,1,END
static const program shape={HEADER(SIZE(BASE)),INPUT_POS,OUTPUT_POS,CODE(0x10040,BASE)};
static const program forward={HEADER(SIZE(PASS)),{1,8,{{56,0,0,3,1,0xf0f}},"TEXCOORD"},OUTPUT_COLOR,CODE(0x40,PASS)};
static const program vs_center=VS(VS_SAMPLE(HALF,HALF,HALF));
static const program vs_edge=VS(VS_SAMPLE(0xbe800000,0x3fa00000,0));
static const program ps_center=PS(DECLARE(0x04001858),COLOR,SAMPLE_LOD(0,HALF,HALF,HALF),END);
static const program ps_edge=PS(DECLARE(0x04001858),COLOR,SAMPLE_LOD(0,0xbe800000,0x3fa00000,0),END);
static const program implicit=PS(DECLARE(0x04001858),COLOR,
    0x0c000045,0x1020f2,0,0x4002,HALF,HALF,0,0,0x107e46,127,0x106000,15,END);
#define EMPTY(kind) PS(DECLARE(kind),COLOR,SAMPLE_LOD(0,0x3f800000,0,0),END)
static const program shapes[]={EMPTY(0x04004058),EMPTY(0x04003058),EMPTY(0x04005058)};

#define SHADER(api,obj,result) SLOT(shader,device,api)(device,&(obj).magic,(obj).size,0,&result)
#define SET(api,slot,value) SLOT(set,context,api)(context,slot,1,&value)
static const viewport port={0,0,4,4,0,1};
static const texture src={2,2,2,1,28,1,0,1,8};
static const texture target_desc={4,4,1,1,28,1,0,0,0x20};
static const texture stage_desc={4,4,1,1,28,1,0,3,0,0x20000};
static const sampler point={0,3,3,3,0,1,1,{0},0,16};
// Red, green, blue and white average to (.5,.5,.5,1) at UV (.5,.5).
// Blending this equally with a magenta second mip gives (.75,.25,.75,1).
static const u32 texels[]={0xff0000ff,0xff00ff00,0xffff0000,0xffffffff,0xffff00ff};
static const initial mips[]={{texels,8},{texels+4,4}};
static object *device,*context,*rt,*back,*none,*other;

static int pixels(object* vs,object* ps,u32 expected) {
    SLOT(bind,context,11)(context,vs,0,0);
    SLOT(bind,context,9)(context,ps,0,0);
    SLOT(indexed,context,12)(context,6,1,1);
    SLOT(copy,context,47)(context,back,rt);
    mapping m;
    if (SLOT(map_fn,context,14)(context,back,0,1,0,&m) || !m.data || m.row<16) return 0;
    for (u32 y=0;y<4;++y) {
        const u32* row=(const u32*)((u8*)m.data+y*m.row);
        for (u32 x=0;x<4;++x) if (row[x]!=expected) return 0;
    }
    SLOT(unmap,context,15)(context,back,0);
    return 1;
}

int entry(u32 test) {
    if (D3D11CreateDevice(0,1,0,0,0,0,7,&device,0,&context)) return 1;
    object *vb,*ib,*layout_obj,*rtv,*image,*view,*sample,*vs,*ps,*extra=0;
    if (BUFFER(vdesc,vdata,vb) || BUFFER(i16,data16,ib) || TEXTURE(target_desc,0,rt) ||
        TEXTURE(stage_desc,0,back) || SLOT(make,device,9)(device,rt,0,&rtv) ||
        SAMPLER(&point,sample) || TEXTURE(src,mips,image) || SRV(image,0,view)) return 2;
    u32 vertex_stage=test==1 || test==3;
    const program* vert=vertex_stage ? &vs_center : &shape;
    const program* frag=vertex_stage ? &forward : test==4 ? shapes : test==5 ? &implicit : &ps_center;
    if (SHADER(12,*vert,vs) || SHADER(15,*frag,ps) ||
        SLOT(make_layout,device,11)(device,layout,1,&vert->magic,vert->size,&layout_obj)) return 3;
    u32 stride=32,offset=0;
    SLOT(ia,context,17)(context,layout_obj);
    SLOT(vertex_buffer,context,18)(context,0,1,&vb,&stride,&offset);
    SLOT(index_buffer,context,19)(context,ib,57,2);
    SLOT(topology,context,24)(context,4);
    SLOT(set_viewport,context,44)(context,1,&port);
    SLOT(target,context,33)(context,1,&rtv,0);
    u32 set_view=vertex_stage?25:8,set_sampler=vertex_stage?26:10,get_sampler=vertex_stage?85:75;
    if (test<=1) {
        SET(set_sampler,15,sample);
        if (!pixels(vs,ps,0)) return 4;
    } else if (test<=3) {
        SET(set_view,127,view);
        if (!pixels(vs,ps,0xffbf40bf)) return 5;
        SET(set_sampler,15,sample);
        SET(set_sampler,15,none);
        SET(get_sampler,15,other);
        if (other || !pixels(vs,ps,0xffbf40bf)) return 6;
        // Outside the [0,1] range, clamp to the blue bottom-left texel.
        if (vertex_stage) {
            if (SHADER(12,vs_edge,extra) || !pixels(extra,ps,0xffff0000)) return 7;
        } else if (SHADER(15,ps_edge,extra) || !pixels(vs,extra,0xffff0000)) return 8;
    } else if (test==4) {
        if (!pixels(vs,ps,0)) return 9;
        for (u32 i=1;i<3;++i) {
            if (SHADER(15,shapes[i],extra) || !pixels(vs,extra,0) || !DROP(extra)) return 10;
            extra=0;
        }
    } else {
        if (!pixels(vs,ps,0)) return 11;
        SET(set_view,127,view);
        if (!pixels(vs,ps,0xff808080)) return 12;
    }
    SLOT(reset,context,110)(context);
    if (DROP(vb) || DROP(ib) || DROP(layout_obj) || DROP(vs) || DROP(ps) || (extra && DROP(extra)) ||
        DROP(view) || DROP(image) || DROP(sample) || DROP(rtv) || DROP(rt) || DROP(back) ||
        DROP(context) || DROP(device)) return 13;
    return PRINT("DXBC null inputs verified\n") ? 0 : 14;
}
