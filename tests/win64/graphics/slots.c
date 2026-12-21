// High-number and low-number resource slots deliberately coexist in the
// same shader. Input descriptors are declared high first, then slot zero.
#include "compute.h"
int _fltused;

typedef struct {
    u32 magic,digest[4],version,size,parts,offset[3];
    u32 isgn,ilen; signature input;
    u32 osgn,olen; signature output;
    u32 shex,slen,words[160];
} shader5;
typedef struct { u32 format,dimension,first,count,flags,reserved; } raw_view;
#define BODY(stage,...) 0x58454853,4*WORDS(__VA_ARGS__),{stage,WORDS(__VA_ARGS__),__VA_ARGS__}
#define CONSTANTS 0x04000059,0x208e46,13,1,0x04000059,0x208e46,0,1
#define SELECT \
    CONSTANTS,0x0300005f,0x1010f2,0, \
    0x04000067,0x1020f2,0,1,0x03000065,0x1020f2,1, \
    0x05000036,0x1020f2,0,0x101e46,0, \
    0x09000000,0x1020f2,1,0x208e46,13,0,0x208e46,0,0,END
static const shader5 select_uv={
    HEADER(WORDS(SELECT)),{1,8,{{56,0,0,3,0,0xf0f}},"POSITION"},
    OUTPUT,{2,8,{{56,0,1,3,0,15},{72,0,0,3,1,15}},"SV_Position","TEXCOORD"},
    BODY(0x10050,SELECT)
};
// Nine declarations of each kind yet only two live bindings.
// Unused declarations must not crowd out the high registers.
#define SPARE(n) 0x0300005a,0x106000,n,0x04001858,0x107000,n,0x5555,0x04000059,0x208e46,n,1
#define PALETTE \
    0x0300005a,0x106000,15,0x0300005a,0x106000,0, \
    0x04001858,0x107000,127,0x5555,0x04001858,0x107000,0,0x5555, \
    CONSTANTS,SPARE(1),SPARE(2),SPARE(3),SPARE(4),SPARE(5),SPARE(6),SPARE(7),\
    0x03001062,0x1010f2,1,0x03000065,0x1020f2,0,0x02000068,2, \
    0x09000045,0x1000f2,0,0x101e46,1,0x107e46,127,0x106000,15, \
    0x09000045,0x1000f2,1,0x101e46,1,0x107e46,0,0x106000,0, \
    0x08000038,0x1000f2,1,0x100e46,1,0x208e46,13,0, \
    0x0a000032,0x1020f2,0,0x100e46,0,0x208e46,0,0,0x100e46,1,END
static shader5 palette={
    HEADER(WORDS(PALETTE)),{1,8,{{56,0,0,3,1,0xf0f}},"TEXCOORD"},
    OUTPUT,{1,8,{{56,0,64,3,0,15}},"SV_Target"},BODY(0x50,PALETTE)
};

static compute add_xor=CODE(
    GROUP(8,1,1),INPUT,
    0x030000a1,0x107000,127,0x030000a1,0x107000,0,0x0300009d,0x11e000,7,
    0x04000059,0x208e46,13,1,0x02000068,3,
    0x06000029,0x100012,0,0x2000a,0x4001,2,
    0x070000a5,0x100012,1,0x10000a,0,0x107006,127,
    0x070000a5,0x100012,2,0x10000a,0,0x107006,0,
    0x08000057,0x100012,2,0x10000a,2,0x20800a,13,0,
    0x0700001e,0x100012,1,0x10000a,1,0x10000a,2,
    0x070000a6,0x11e012,7,0x10000a,0,0x10000a,1,END
);
static const u32 pixels_a[]={0xa1c34581,0xa2c54783,0xa3c74985,0xa4c94b87};
static const u32 pixels_b[]={0xb1125634,0xb2145836,0xb3165a38,0xb4185c3a};
static const u32 left[]={5,7,9,11,0,~0u,0xa0000000,0x12345678};
static const u32 right[]={0,1,2,3,4,5,0x80000000,0x12341234};
static const u32 mask[]={0xaff000af,0,0,0};
static const float offset[]={1.25f,.5f,0,0},origin[]={.125f,.25f,0,0},zeroes[]={0,0,0,0};
static const float rb[]={1,0,1,0},ga[]={0,1,0,1};
static const initial a_data={pixels_a,8},b_data={pixels_b,8},p_data={left},q_data={right};
static const initial c_data[]={{origin},{offset},{zeroes},{rb},{ga},{mask}};
static const texture src={2,2,1,1,28,1,0,0,0x28};
static const texture dst={8,8,1,1,28,1,0,0,0x20},stage={8,8,1,1,28,1,0,3,0,0x20000};
static const buffer cb={16,1,4},input={32,1,8,0,0x20},output={32,0,0x88,0,0x20},read={32,3,0,0x20000};
static const raw_view srv_raw={39,11,0,8,1},uav_raw={39,1,0,8,1};
static const sampler repeat={0,1,3,3,0,1,1,{0},0,16},clamp={0,3,3,3,0,1,1,{0},0,16};
static const viewport port={0,0,8,8,0,1};
static object *device,*context,*vb,*ib,*vs,*ps,*cs,*inputs,*point,*edge,*c[6];
static object *a,*b,*rt,*back,*rtv,*ta,*tb,*duplicate,*other;
static object *p,*q,*r,*stage_buffer,*rp,*rq,*rr,*write;
#define SET(api,n,o) SLOT(set,context,api)(context,n,1,&o)
#define PS(o) SLOT(shader,device,15)(device,&palette.magic,palette.size,0,&o)
#define SET_U(n) SLOT(uav_set,context,68)(context,n,1,&write,0)
#define COLOR(hi,lo) (((hi)&0x00ff00ff)|((lo)&0xff00ff00))

static int invalid_inputs(void) {
    // Invalid and duplicate s15, t127 and b13 bindings are rejected
    // without creating objects, as is u8 on the D3D11.0 feature level.
    const u32 words[]={4,10,18},limit[]={16,128,14};
    for (u32 i=0;i<3;++i) {
        u32 old=palette.words[words[i]];
        palette.words[words[i]]=limit[i];
        if (!PS(other) || other) return 0;
        palette.words[words[i]]=0;
        if (!PS(other) || other) return 0;
        palette.words[words[i]]=old;
    }
    // A reference without a declaration is also invalid even when the
    // register itself is legal. The two samples start 37 words from END.
    u32 start=palette.words[1]-37;
    palette.words[start+6]=126;
    if (!PS(other) || other) return 0;
    palette.words[start+6]=127;
    palette.words[start+8]=14;
    if (!PS(other) || other) return 0;
    palette.words[start+8]=15;
    add_xor.words[16]=8;
    return CS(add_xor,other)!=0 && !other;
}

static int render(u32 expected) {
    mapping m;
    SLOT(indexed,context,12)(context,6,1,1);
    COPY(back,rt);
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
    if (SLOT(shader,device,12)(device,&select_uv.magic,select_uv.size,0,&vs) ||
        SLOT(make_layout,device,11)(device,layout,1,&select_uv.magic,select_uv.size,&inputs) ||
        PS(ps) || CS(add_xor,cs)) return 2;
    if (!invalid_inputs()) return 3;
    if (BUFFER(vdesc,vdata,vb) || BUFFER(i16,data16,ib) ||
        TEXTURE(src,&a_data,a) || TEXTURE(src,&b_data,b) ||
        TEXTURE(dst,0,rt) || TEXTURE(stage,0,back) ||
        SRV(a,0,ta) || SRV(b,0,tb) || SLOT(make,device,9)(device,a,0,&duplicate) ||
        SLOT(make,device,9)(device,rt,0,&rtv) ||
        SAMPLER(&repeat,point) || SAMPLER(&clamp,edge)) return 4;
    for (u32 i=0;i<6;++i) if (BUFFER(cb,c_data[i],c[i])) return 5;
    if (BUFFER(input,p_data,p) || BUFFER(input,q_data,q) ||
        SLOT(make,device,3)(device,&output,0,&r) || SLOT(make,device,3)(device,&read,0,&stage_buffer) ||
        SRV(p,&srv_raw,rp) || SRV(q,&srv_raw,rq) || SRV(r,&srv_raw,rr) || UAV(r,&uav_raw,write)) return 6;
    SET(67,127,rr);
    SET_U(7);
    SET(105,127,other);
    if (other) return 7;
    SET(106,7,other);
    if (other!=write || !DROP(other)) return 8;
    SET(67,127,rp); SET(67,0,rq); SET(71,13,c[5]);
    SET_CS(cs);
    u32 stride=32,offset_bytes=0;
    SLOT(ia,context,17)(context,inputs);
    SLOT(vertex_buffer,context,18)(context,0,1,&vb,&stride,&offset_bytes);
    SLOT(index_buffer,context,19)(context,ib,57,2);
    SLOT(topology,context,24)(context,4);
    SLOT(bind,context,11)(context,vs,0,0);
    SLOT(bind,context,9)(context,ps,0,0);
    SLOT(set_viewport,context,44)(context,1,&port);
    SET(7,0,c[0]); SET(7,13,c[1]);
    SET(16,0,c[3]); SET(16,13,c[4]);
    SET(10,0,edge); SET(10,15,point);
    SET(8,0,tb); SET(8,127,ta);
    SLOT(target,context,33)(context,1,&duplicate,0);
    SET(73,127,other);
    if (other) return 9;
    SET(73,0,other);
    if (other!=tb || !DROP(other)) return 10;
    SLOT(target,context,33)(context,1,&rtv,0);
    SET(8,127,ta);
    if (test) {
        if (test<=2 && !invalid_sample_texture(device,context,8,127,test==1)) return 11;
        if (test==3 && !mapped_constants_for_draw(device,context,16,13)) return 11;
        if (test==4) SET_U(8);
        if (test==5) SLOT(uav_set,context,68)(context,7,2,&write,0);
        if (test==6 && !mapped_constants_for_draw(device,context,7,13)) return 11;
        if (test==7) {
            if (!mapped_constants_for_draw(device,context,71,13)) return 11;
            DISPATCH(1,1,1);
        }
        SLOT(indexed,context,12)(context,6,1,1);
        return 11;
    }
    // UV=(1.375,.75) chooses the lower left through s15 and the lower
    // right through s0. Swapping the two textures, the samplers and
    // the two channel masks exposes any accidentally aliased slots.
    if (!render(COLOR(pixels_a[2],pixels_b[3]))) return 12;
    SET(8,127,tb); SET(8,0,ta);
    if (!render(COLOR(pixels_b[2],pixels_a[3]))) return 13;
    SET(10,15,edge); SET(10,0,point);
    if (!render(COLOR(pixels_b[3],pixels_a[2]))) return 14;
    SET(16,0,c[4]); SET(16,13,c[3]);
    if (!render(COLOR(pixels_a[2],pixels_b[3]))) return 15;
    SET(7,13,c[2]);  // UV=(.125,.25), both at top left
    if (!render(COLOR(pixels_a[0],pixels_b[0]))) return 16;
    DISPATCH(1,1,1);
    COPY(stage_buffer,r);
    mapping m;
    if (SLOT(map_fn,context,14)(context,stage_buffer,0,1,0,&m) || !m.data || m.row<32) return 17;
    for (u32 i=0;i<8;++i)
        if (((u32*)m.data)[i]!=left[i]+(right[i]^mask[0])) return 18;
    SLOT(unmap,context,15)(context,stage_buffer,0);
    SLOT(reset,context,110)(context);
    for (u32 i=0;i<6;++i) if (DROP(c[i])) return 19;
    if (DROP(ta) || DROP(tb) || DROP(duplicate) || DROP(rtv) || DROP(point) || DROP(edge) ||
        DROP(rp) || DROP(rq) || DROP(rr) || DROP(write) || DROP(p) || DROP(q) || DROP(r) ||
        DROP(stage_buffer) || DROP(a) || DROP(b) || DROP(rt) || DROP(back) ||
        DROP(vs) || DROP(ps) || DROP(cs) || DROP(inputs) || DROP(vb) || DROP(ib) ||
        DROP(context) || DROP(device)) return 20;
    return PRINT("DXBC high slots verified 320 pixels and 8 raw words\n") ? 0 : 21;
}
