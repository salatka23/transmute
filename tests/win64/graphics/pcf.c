// D3D11 sample_c compares reference against texel.R at each tap before
// filtering. 2x2 depth plane at x=.25 and .75 holds .5 and .75. At
// x=.375 a linear lookup combines 3/4 of the left and 1/4 of the right.
#include "quad.h"
int _fltused;

typedef void (*clear_z)(object*,object*,u32,float,u8);
#define COUNT(...) (2+sizeof((const u32[]){__VA_ARGS__})/sizeof(u32))
#define CODE(stage,...) 0x52444853,4*COUNT(__VA_ARGS__),{stage,COUNT(__VA_ARGS__),__VA_ARGS__}
#define INPUT_UV {1,8,{{56,0,0,3,1,0xf0f}},"TEXCOORD"}
#define TARGET OUTPUT,{1,8,{{56,0,64,3,0,15}},"SV_Target"}
#define DECLARE 0x0300085a,0x106000,15,0x04001858,0x107000,127,0x5555
#define TEXCOORD 0x03001062,0x1010f2,1
#define OUTPUT_COLOR 0x03000065,0x1020f2,0
#define SOURCE 0x10700a,127,0x106000,15
#define HALF 0x3f000000
#define LZ(dst,ref) 0x0e000047,0x1020f2,dst,0x4002,0x3ec00000,HALF,0,0,SOURCE,0x4001,ref
#define END 0x0100003e
#define PASS TEXCOORD,OUTPUT_COLOR,0x05000036,0x1020f2,0,0x101e46,1,END
#define PCF DECLARE,TEXCOORD,OUTPUT_COLOR,0x0b000046,0x1020f2,0,0x101e46,1,SOURCE,0x4001,HALF,END
#define STATIC DECLARE,OUTPUT_COLOR,LZ(0,HALF),END
#define VERTEX DECLARE,0x0300005f,0x1010f2,0,0x04000067,0x1020f2,0,1, \
    0x03000065,0x1020f2,1,0x05000036,0x1020f2,0,0x101e46,0,LZ(1,0x3f200000),END
static const program paint={HEADER(COUNT(PASS)),INPUT_UV,TARGET,CODE(0x40,PASS)};
static program compare={HEADER(COUNT(PCF)),INPUT_UV,TARGET,CODE(0x40,PCF)};
static const program level0={HEADER(COUNT(STATIC)),{0,8},TARGET,CODE(0x40,STATIC)};
static const program vertex_lz={
    HEADER(COUNT(VERTEX)),{1,8,{{56,0,0,3,0,0xf0f}},"POSITION"},
    OUTPUT,{2,8,{{56,0,1,3,0,15},{72,0,0,3,1,15}},"SV_Position","TEXCOORD"},
    CODE(0x10040,VERTEX)
};

#define SHADER(api,obj,result) SLOT(shader,device,api)(device,&obj.magic,obj.size,0,&result)
#define SET(api,slot,value) SLOT(set,context,api)(context,slot,1,&value)
#define DRAW() SLOT(indexed,context,12)(context,6,1,1)
#define OUTPUT_TO(z) SLOT(target,context,33)(context,1,&rtv,z)
#define PORT(v) SLOT(set_viewport,context,44)(context,1,&v)
#define PS(shader) SLOT(bind,context,9)(context,shader,0,0)
#define VS(shader) SLOT(bind,context,11)(context,shader,0,0)
static const texture typeless={2,2,1,1,39,1,0,0,0x48};
static const texture target_desc={2,2,1,1,2,1,0,0,0x20};
static const texture stage_desc={2,2,1,1,2,1,0,3,0,0x20000};
static const texture ordinary={2,2,1,1,28,1,0,0,8};
static const u32 dsv_desc[]={40,3,0,0,0,0};
static const srv view_desc={41,4,0,1};
static const viewport left={0,0,1,2,0,1},full={0,0,2,2,0,1};
static object *device,*context,*rt,*back,*rtv,*image,*dsv,*view,*other,*none;
static object *vs,*ps,*v_lz,*p_lz,*color;
static sampler state={0x80,3,3,3,0,1,2,{0},0,16};

static int screen(u32 a,u32 b) {
    // All four channels receive the comparison result, including alpha.
    static const u32 bits[]={0,0x3e800000,0x3f000000,0x3f400000,0x3f800000};
    DRAW();
    SLOT(copy,context,47)(context,back,rt);
    mapping m;
    if (SLOT(map_fn,context,14)(context,back,0,1,0,&m) || !m.data || m.row<32) return 0;
    for (u32 y=0;y<2;++y) {
        const u32* row=(const u32*)((u8*)m.data+y*m.row);
        for (u32 x=0;x<8;++x) if (row[x]!=bits[x<4?a:b]) return 0;
    }
    SLOT(unmap,context,15)(context,back,0);
    return 1;
}

static int sample(u32 filter,u32 comparison,u32 slot) {
    object *sampler_state,*again;
    state.filter=filter;
    state.comparison=comparison;
    if (SAMPLER(&state,sampler_state) || SAMPLER(&state,again) || again!=sampler_state || !DROP(again)) return 0;
    sampler actual;
    SLOT(describe,sampler_state,7)(sampler_state,&actual);
    if (actual.filter!=filter || actual.comparison!=comparison) return 0;
    SET(slot,15,sampler_state);
    return DROP(sampler_state)!=0;
}

static int reject(u32 index,u32 value) {
    u32 original=compare.words[index];
    compare.words[index]=value;
    u32 hr=SHADER(15,compare,other);
    compare.words[index]=original;
    return hr!=0 && !other;
}

int entry(u32 test) {
    if (D3D11CreateDevice(0,1,0,0,0,0,7,&device,0,&context)) return 1;
    if (SHADER(15,compare,ps) || SHADER(15,level0,p_lz) || SHADER(12,vertex_lz,v_lz)) return 2;
    if (!reject(2,0x0300005a) || !reject(20,0x10701a) || !reject(24,0x4002)) return 3;
    state.comparison=0;
    if (!SAMPLER(&state,other) || other) return 4;
    object *vb,*ib,*layout_obj,*pos;
    if (BUFFER(vdesc,vdata,vb) || BUFFER(i16,data16,ib) || SHADER(12,vertex,vs) || SHADER(15,paint,color) ||
        SLOT(make_layout,device,11)(device,layout,2,&vertex.magic,vertex.size,&layout_obj) ||
        SLOT(make_layout,device,11)(device,layout,1,&vertex_lz.magic,vertex_lz.size,&pos)) return 5;
    if (TEXTURE(typeless,0,image) || SRV(image,&view_desc,view) ||
        SLOT(make,device,10)(device,image,dsv_desc,&dsv) ||
        TEXTURE(target_desc,0,rt) || TEXTURE(stage_desc,0,back) ||
        SLOT(make,device,9)(device,rt,0,&rtv)) return 6;
    u32 stride=32,offset=0;
    SLOT(ia,context,17)(context,layout_obj);
    SLOT(vertex_buffer,context,18)(context,0,1,&vb,&stride,&offset);
    SLOT(index_buffer,context,19)(context,ib,57,2);
    SLOT(topology,context,24)(context,4);
    VS(vs);
    if (test) {
        object *input=view;
        if (test==2) {
            if (TEXTURE(ordinary,0,other) || SRV(other,0,input)) return 7;
        }
        PORT(full); OUTPUT_TO(0); PS(ps); SET(8,127,input);
        if (!sample(test==1 ? 0 : 0x80,2,10)) return 8;
        DRAW();
        return 9;
    }
    OUTPUT_TO(dsv);
    SLOT(clear_z,context,53)(context,dsv,1,.75f,0);
    PORT(left); PS(color); DRAW();
    OUTPUT_TO(0); PORT(full); SET(8,127,view);
    // Compare .5 with left=.5 (equal) and right=.75 (less). Enumerate
    // NEVER, LESS, EQUAL, LEQUAL, GREATER, NOTEQUAL, GEQUAL, ALWAYS.
    static const u32 eq[]={0,0,1,1,0,0,1,1},lt[]={0,1,0,1,0,1,0,1};
    for (u32 i=0;i<8;++i) {
        PS(ps);
        if (!sample(0x80,i+1,10) || !screen(4*eq[i],4*lt[i])) return 10+i;
        PS(p_lz);
        u32 value=3*eq[i]+lt[i];
        if (!sample(0x94,i+1,10) || !screen(value,value)) return 18+i;
    }
    // A NULL SRV returns zero even if the comparison is ALWAYS.
    SET(8,127,none);
    if (!screen(0,0)) return 26;
    // A vertex lookup compares .625 > z, yielding just the left taps.
    SLOT(ia,context,17)(context,pos);
    VS(v_lz); PS(color); SET(25,127,view);
    if (!sample(0x94,5,26) || !screen(3,3)) return 27;
    SLOT(reset,context,110)(context);
    if (DROP(vb) || DROP(ib) || DROP(layout_obj) || DROP(pos) || DROP(vs) || DROP(ps) ||
        DROP(v_lz) || DROP(p_lz) || DROP(color) || DROP(dsv) || DROP(view) || DROP(image) ||
        DROP(rtv) || DROP(rt) || DROP(back) || DROP(context) || DROP(device)) return 28;
    return PRINT("DXBC PCF verified 72 float4s\n") ? 0 : 29;
}
