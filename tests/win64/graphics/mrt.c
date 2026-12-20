// Eight distinct outputs of one guest pixel shader. Each target is one
// non-overlapping slice of the same Texture2DArray.
#include "quad.h"
int _fltused;

typedef struct {
    u32 enabled,source,destination,operation,alpha_source,alpha_destination,alpha_operation;
    u8 mask,pad[3];
} blend_target;
typedef struct { u32 coverage,independent; blend_target targets[8]; } blend;
typedef struct { u32 format,dimension,mip,first,count; } rtv;
typedef struct { u32 format,dimension,mip,levels,first,count; } view;
typedef void (*set_blend)(object*,object*,const float*,u32);
typedef void (*get_targets)(object*,u32,object**,object**);
typedef struct {
    u32 magic,digest[4],version,size,parts,offset[3];
    u32 isgn,ilen,in_count,in_start;
    u32 osgn,olen,out_count,out_start;
    semantic records[8]; char name[16];
    u32 shex,slen,words[96];
} output_shader;
_Static_assert(sizeof(blend)==264 && __builtin_offsetof(output_shader,words)==292,"D3D11 wire layout");
#define SET(obj,mask) SLOT(set_blend,context,35)(context,obj,factors,mask)
#define TARGETS(n,values) SLOT(target,context,33)(context,n,values,0)
#define SRVS(slot,p) SLOT(set,context,slot)(context,0,2,p)
#define DRAW() SLOT(indexed,context,12)(context,6,1,1)
#define ONE 0x3f800000

typedef u32 (*make_blend)(object*,const blend*,object**);
#define BLEND(desc,out) SLOT(make_blend,device,20)(device,&desc,&out)
static output_shader code={
    0x43425844,{0},1,0,3,{44,60,284},
    0x4e475349,8,0,8,0x4e47534f,216,8,8,{{0}},"SV_Target",0x58454853
};
static const texture images={4,4,1,8,28,1,0,0,0x28};
static const texture read_desc={4,4,1,8,28,1,0,3,0,0x20000};
static const texture small={2,2,1,1,28,1,0,0,0x20};
static const viewport port={0,0,4,4,0,1};
static const float factors[]={1,0,1,0};
static blend individual={0,1,{
    {0,0,0,0,0,0,0,1},    // red only
    {0,0,0,0,0,0,0,10},   // green and alpha only
    {1,2,2,1,1,1,1,15},   // add RGB, zero alpha
    {1,2,2,4,2,2,5,15},   // min RGB, max alpha
    {1,2,2,5,2,2,4,15},   // max RGB, min alpha
    {1,2,2,3,2,1,1,15},   // destination minus source
    {1,2,2,2,2,2,2,15},   // source minus destination
    {1,14,1,1,2,1,1,15}   // constant RGB factors
}};
static const blend common={0,0,{{0,0,0,0,0,0,0,9},{1,~0u,~0u,0,0,0,0,0xff}}};
static const view first_read={28,5,0,1,0,1},last_read={28,5,0,1,7,1};
static object *device,*context,*vb,*ib,*vs,*ps,*last,*inputs,*back,*image,*other,*independent,*shared;
static object *targets[8],*reverse[8],*sparse[8],*observed[8],*reads[2],*sampled[2];
static blend result;

static u32 shader_outputs(u32 count,int malformed,object** out) {
    u32* w=code.words;
    u32 n=0;
    w[n++]=0x50; w[n++]=0;
    for (u32 i=0;i<count;++i) {
        const u32 reg=count==1 ? 7 : i;
        code.records[i]=(semantic){200,reg,64,3,reg,15};
        w[n++]=0x03000065; w[n++]=0x1020f2; w[n++]=reg;
    }
    for (u32 i=0;i<count;++i) {
        w[n++]=0x08000036; w[n++]=0x1020f2; w[n++]=count==1 ? 7 : i;
        w[n++]=0x4002;
        for (u32 j=0;j<3;++j) w[n++]=(i&(1u<<j)) ? ONE : 0;
        w[n++]=ONE;
    }
    if (malformed==1) code.records[count-1].index=0;
    if (malformed==2) code.records[count-1].reg=8;
    w[n++]=0x0100003e; w[1]=n;
    code.size=292+4*n; code.slen=4*n; code.out_count=count;
    return SLOT(shader,device,15)(device,&code.magic,code.size,0,out);
}

static u32 expected(u32 phase,u32 layer) {
    // The second draw reverses the binding order so source and
    // destination RGB are complements. Values below are by array slice.
    static const u32 reversed[]={
        0xffff00ff,0x00ffff00,0xff00ff00,0xffffffff,
        0xff000000,0x00ffffff,0xffff0000,0xffffff00
    };
    u32 rgb=0xff000000u|((layer&1)?0xff:0)|((layer&2)?0xff00:0)|((layer&4)?0xff0000:0);
    if (!phase) return rgb;
    if (phase==1) return reversed[layer];
    if ((phase>=4 && layer==0) || (phase==5 && layer==7)) return 0xff000000;
    return (reversed[layer]&0xffff00)|(rgb&0xff0000ff);
}

static int verify(u32 phase) {
    DRAW();
    SLOT(copy,context,47)(context,back,image);
    for (u32 i=0;i<8;++i) {
        mapping m;
        if (SLOT(map_fn,context,14)(context,back,i,1,0,&m) || !m.data || m.row<16) return 0;
        for (u32 y=0;y<4;++y) {
            const u32* row=(const u32*)((u8*)m.data+y*m.row);
            for (u32 x=0;x<4;++x) if (row[x]!=expected(phase,i)) return 0;
        }
        SLOT(unmap,context,15)(context,back,i);
    }
    return 1;
}

static int bindings(object** values) {
    object* depth=image;
    SLOT(get_targets,context,89)(context,8,observed,&depth);
    if (depth) return 0;
    for (u32 i=0;i<8;++i) {
        if (observed[i]!=(values ? values[i] : 0)) return 0;
        if (observed[i] && DROP(observed[i])!=2) return 0;
    }
    return 1;
}

int entry(u32 test) {
    if (D3D11CreateDevice(0,1,0,0,0,0,7,&device,0,&context)) return 1;
    if (shader_outputs(8,0,&ps) || shader_outputs(1,0,&last)) return 2;
    if (!shader_outputs(8,1,&other) || other || !shader_outputs(8,2,&other) || other) return 3;
    if (TEXTURE(images,0,image) || TEXTURE(read_desc,0,back)) return 4;
    rtv slice={28,5,0,0,1};
    for (u32 i=0;i<8;++i) {
        slice.first=i;
        if (SLOT(make,device,9)(device,image,&slice,&targets[i])) return 5;
        reverse[7-i]=targets[i];
    }
    if (test==1) TARGETS(9,targets);
    if (test==2) { reverse[7]=reverse[0]; TARGETS(8,reverse); }
    if (test==3) {
        if (SLOT(make,device,9)(device,image,&slice,&reverse[7])) return 6;
        TARGETS(8,reverse);
    }
    if (test==4) {
        if (TEXTURE(small,0,other) || SLOT(make,device,9)(device,other,0,&reverse[7])) return 7;
        TARGETS(8,reverse);
    }
    if (test) return 8;
    if (BLEND(individual,independent) || BLEND(common,shared) || BLEND(individual,other) ||
        independent!=other || DROP(other)!=1) return 9;
    SLOT(describe,independent,7)(independent,&result);
    if (result.independent!=1 || result.targets[7].source!=14 || result.targets[1].mask!=10) return 10;
    individual.targets[7].mask=16;
    if (!BLEND(individual,other) || other) return 11;
    if (SRV(image,&first_read,reads[0]) || SRV(image,&last_read,reads[1])) return 12;
    SRVS(8,reads);
    TARGETS(2,targets);
    SRVS(73,sampled);
    if (sampled[0] || sampled[1]!=reads[1] || !DROP(sampled[1])) return 13;
    TARGETS(8,targets);
    SRVS(8,reads);
    SRVS(73,sampled);
    if (sampled[0] || sampled[1] || !bindings(targets)) return 14;
    if (SLOT(shader,device,12)(device,&vertex.magic,vertex.size,0,&vs) ||
        SLOT(make_layout,device,11)(device,layout,2,&vertex.magic,vertex.size,&inputs) ||
        BUFFER(vdesc,vdata,vb) || BUFFER(i16,data16,ib)) return 15;
    u32 stride=32,offset=0;
    SLOT(ia,context,17)(context,inputs);
    SLOT(vertex_buffer,context,18)(context,0,1,&vb,&stride,&offset);
    SLOT(index_buffer,context,19)(context,ib,57,2);
    SLOT(topology,context,24)(context,4);
    SLOT(bind,context,11)(context,vs,0,0);
    SLOT(bind,context,9)(context,ps,0,0);
    SLOT(set_viewport,context,44)(context,1,&port);
    if (!verify(0)) return 16;
    TARGETS(8,reverse);
    SET(independent,~0u);
    if (!bindings(reverse) || !verify(1)) return 17;
    TARGETS(8,targets);
    SET(shared,~0u);
    if (!verify(2)) return 18;
    SET(independent,0);
    if (!verify(3)) return 19;
    SLOT(bind,context,9)(context,last,0,0);
    SET(0,~0u);
    sparse[7]=targets[0];
    TARGETS(8,sparse);
    if (!bindings(sparse) || !verify(4)) return 20;
    TARGETS(8,targets);
    if (!verify(5)) return 21;
    TARGETS(0,0);
    if (!bindings(0)) return 22;
    TARGETS(8,reverse);
    for (u32 i=0;i<8;++i) if (DROP(targets[i])!=1) return 23;
    SLOT(reset,context,110)(context);
    if (DROP(vb) || DROP(ib) || DROP(inputs) || DROP(vs) || DROP(ps) || DROP(last) ||
        DROP(reads[0]) || DROP(reads[1]) || DROP(independent) || DROP(shared) ||
        DROP(image) || DROP(back) || DROP(context) || DROP(device)) return 24;
    return PRINT("DXBC MRT verified 768 pixels across eight target slots\n") ? 0 : 25;
}
