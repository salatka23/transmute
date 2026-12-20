// Original SM4 DXBC and data. A 4x4 grid exercises nonconsecutive IA slots,
// independent stepping rates, a nonzero base instance and signed base vertex.
#include "quad.h"
int _fltused;

typedef void (*instanced)(object*,u32,u32,u32,u32);
typedef void (*indexed_instanced)(object*,u32,u32,u32,int,u32);
typedef void (*get_streams)(object*,u32,u32,object**,u32*,u32*);
typedef void (*get_object)(object*,object**);
typedef void (*get_topology)(object*,u32*);

typedef struct { u32 count,offset; semantic records[4]; char a[16],b[16],c[16],d[16]; } inputs;
typedef struct {
    u32 magic,digest[4],version,size,parts,offset[3];
    u32 isgn,ilen; inputs input;
    u32 osgn,olen; signature output;
    u32 shdr,slen,words[50];
} vertex_program;
_Static_assert(__builtin_offsetof(vertex_program,words)==324,"instanced shader offsets");
static const vertex_program transform={
    0x43425844,{0},1,sizeof(vertex_program),3,{44,220,316},0x4e475349,168,
    {4,8,{{104,0,0,3,0,0xf0f},{120,0,0,3,1,0xf0f},{136,0,0,3,2,0xf0f},{152,0,0,3,3,0xf0f}},
        "POSITION","SCALE","TRANSLATE","COLOR"},
    OUTPUT,{2,8,{{56,0,1,3,0,15},{72,0,0,3,1,15}},"SV_Position","COLOR"},
    0x52444853,200,{
        0x10040,50, 0x04000059,0x208e46,7,1,
        0x0300005f,0x1010f2,0, 0x0300005f,0x1010f2,1,
        0x0300005f,0x1010f2,2, 0x0300005f,0x1010f2,3,
        0x04000067,0x1020f2,0,1, 0x03000065,0x1020f2,1, 0x02000068,1,
        0x07000038,0x1000f2,0,0x101e46,0,0x101e46,1, // mul r0,v0,v1
        0x07000000,0x1020f2,0,0x100e46,0,0x101a46,2, // add o0,r0,v2.xyzz
        0x08000038,0x1020f2,1,0x101e46,3,0x208e46,7,0, // mul o1,v3,cb7[0]
        0x0100003e
    }
};
static const program paint={
    HEADER(14),{1,8,{{56,0,0,3,1,0xf0f}},"COLOR"},
    OUTPUT,{1,8,{{56,0,64,3,0,15}},"SV_Target"},
    0x52444853,56,{
        0x40,14, 0x03001062,0x1010f2,1, 0x03000065,0x1020f2,0,
        0x05000036,0x1020f2,0,0x101e46,1, 0x0100003e
    }
};
static element streams[]={
    {"position",0,16,4,0,0,0},         // R32G32_FLOAT expands to (x,y,0,1)
    {"TRANSLATE",0,6,30,0,1,1},       // R32G32B32_FLOAT
    {"COLOR",0,28,31,0,1,2},          // R8G8B8A8_UNORM, two instances per color
    {"SCALE",0,2,30,~0u,1,1}          // append after slot 30, not 31
};
static const float points[][2]={{0},{0},{-1,1},{1,1},{-1,-1},{-1,-1},{1,1},{1,-1}};
static const u16 half_points[][2]={
    {0},{0},{0xbc00,0x3c00},{0x3c00,0x3c00},{0xbc00,0xbc00},
    {0xbc00,0xbc00},{0x3c00,0x3c00},{0x3c00,0xbc00}
};
static const u16 order[]={0xffff,0xffff,2,3,4,5,6,7};
static const float tint[]={1,1,0,1};
static const u32 colors[]={
    0xffc0ffee,0xff9a1435,0xff7ae41b,0xff55ca82,0xffab4cb2,0,0,0,0,
    0xff66b7ee,0xff9924dc,0xffbbd6ad,0xff77c858,0xff96c925
};
static float transforms[18][7];
static struct { float shift[3]; u16 scale[4]; } compact[18];
static u32 signed_colors[14],packed;
static buffer xy_desc={sizeof(points),1,1},index_desc={sizeof(order),1,2};
static buffer transform_desc={sizeof(transforms),1,1},color_desc={sizeof(colors),1,1};
static const buffer cb_desc={sizeof(tint),1,4};
static initial xy_data={points},index_data={order},transform_data={transforms};
static initial color_data={colors},cb_data={tint};
static const texture target_desc={64,64,1,1,28,1,0,0,0x20};
static const texture stage_desc={64,64,1,1,28,1,0,3,0,0x20000};
static const viewport port={0,0,64,64,0,1};
static const float clear_color[]={0,0,0,1};
static object *device,*context,*vb,*ib,*matrices,*palette,*constants,*vs,*ps,*rt,*rtv,*stage;
static object *layout_obj,*fixed,*other;

#define LAYOUT(p) SLOT(make_layout,device,11)(device,streams,4,&transform.magic,transform.size,&(p))
#define BIND(first,n,p,s,o) SLOT(vertex_buffer,context,18)(context,first,n,p,s,o)
#define GET(first,n,p,s,o) SLOT(get_streams,context,79)(context,first,n,p,s,o)
#define DRAW(n,first,base,start) SLOT(indexed_instanced,context,20)(context,6,n,first,base,start)
#define ARRAY(n,first,start) SLOT(instanced,context,21)(context,6,n,first,start)

// An SNORM byte represents max(-1, n/127). The target's UNORM
// conversion clamps negatives to zero and rounds 255*n/127.
static u32 channel(u32 n) {
    n&=255;
    return n>=128 ? 0 : 2*n+(n>=64);
}

static int verify(u32 constant) {
    mapping mapped;
    SLOT(copy,context,47)(context,stage,rt);
    if (SLOT(map_fn,context,14)(context,stage,0,1,0,&mapped) || !mapped.data || mapped.row<256) return 0;
    for (u32 y=0;y<64;y++) {
        const u32* row=(const u32*)((const u8*)mapped.data+y*mapped.row);
        for (u32 x=0;x<64;x++) {
            // The NDC half extent is 3/16 of a half viewport. Each tile
            // covers 12x12 pixel centers with a two-pixel margin per side.
            u32 tile=(y/16)*4+x/16;
            u32 index=tile<8 ? 1+tile/2 : 9+(tile-8)/2;
            if (constant && tile>=12) index=13;
            u32 expected=0xff000000;
            if ((x&15)>=2 && (x&15)<14 && (y&15)>=2 && (y&15)<14)
                expected=packed ? (0xff000000|channel(colors[index])|(channel(colors[index]>>8)<<8)) :
                                  colors[index]&0xff00ffff;
            if (row[x]!=expected) return 0;
        }
    }
    SLOT(unmap,context,15)(context,stage,0);
    return 1;
}

int entry(u32 test) {
    if (D3D11CreateDevice(0,1,0,0,0,0,7,&device,0,&context)) return 1;
    if (SLOT(shader,device,12)(device,&transform.magic,transform.size,0,&vs) ||
        SLOT(shader,device,15)(device,&paint.magic,paint.size,0,&ps)) return 2;
    packed=test==9;
    if (packed) {
        streams[0].format=34; // R16G16_FLOAT
        streams[2].format=31; // R8G8B8A8_SNORM
        streams[3].format=10; // R16G16B16A16_FLOAT
        xy_data.data=half_points; xy_desc.size=sizeof(half_points);
        transform_data.data=compact; transform_desc.size=sizeof(compact);
        for (u32 j=0;j<14;++j) signed_colors[j]=0x7f000000|(colors[j]&0xffffff);
        color_data.data=signed_colors;
    }
    if (LAYOUT(layout_obj)) return 3;
    streams[2].step=0; // A zero divisor never advances, even on an instanced draw.
    if (LAYOUT(fixed)) return 4;
    streams[2].step=2;
    streams[0].step=1;
    if (!LAYOUT(other) || other) return 5;
    streams[0].step=0; streams[3].step=2;
    if (!LAYOUT(other) || other) return 6;
    streams[3].step=1; streams[2].slot=32;
    if (!LAYOUT(other) || other) return 7;
    streams[2].slot=31;
    for (u32 i=0;i<16;++i) {
        float* m=transforms[i+2];
        m[0]=(float)(i%4)*.5f-.75f; m[1]=.75f-(float)(i/4)*.5f;
        m[2]=0; m[3]=m[4]=.1875f; m[5]=m[6]=1;
        compact[i+2].shift[0]=m[0]; compact[i+2].shift[1]=m[1];
        compact[i+2].scale[0]=compact[i+2].scale[1]=0x3200; // 3/16
        compact[i+2].scale[2]=compact[i+2].scale[3]=0x3c00; // 1
    }
    if (BUFFER(xy_desc,xy_data,vb) || BUFFER(index_desc,index_data,ib) ||
        BUFFER(transform_desc,transform_data,matrices) || BUFFER(color_desc,color_data,palette) ||
        BUFFER(cb_desc,cb_data,constants) || TEXTURE(target_desc,0,rt) || TEXTURE(stage_desc,0,stage) ||
        SLOT(make,device,9)(device,rt,0,&rtv)) return 8;
    object* buffers[]={matrices,palette};
    u32 stride[]={28,4},offset[]={28,0},xy_stride=8,xy_offset=8;
    if (packed) { stride[0]=offset[0]=20; xy_stride=xy_offset=4; }
    SLOT(ia,context,17)(context,layout_obj);
    BIND(4,1,&vb,&xy_stride,&xy_offset);
    BIND(30,2,buffers,stride,offset);
    SLOT(index_buffer,context,19)(context,ib,57,2);
    SLOT(topology,context,24)(context,4);
    SLOT(bind,context,11)(context,vs,0,0);
    SLOT(bind,context,9)(context,ps,0,0);
    SLOT(set,context,7)(context,7,1,&constants);
    SLOT(set_viewport,context,44)(context,1,&port);
    SLOT(target,context,33)(context,1,&rtv,0);
    // Neither zero vertices nor zero instances may submit Metal work.
    DRAW(0,1,-1,1);
    SLOT(instanced,context,21)(context,0,2,0,0);
    if (test==1) { buffers[1]=0; BIND(30,2,buffers,stride,offset); DRAW(8,1,-1,1); }
    if (test==2) { offset[1]=48; BIND(30,2,buffers,stride,offset); DRAW(8,1,-1,1); }
    if (test==3) BIND(31,2,buffers,stride,offset);
    if (test==4) DRAW(8,1,-3,1);
    if (test==5) ARRAY(8,~0u,1);
    if (test==6) ARRAY(4,1,~0u);
    if (test==7) BIND(4,1,&ib,&xy_stride,&xy_offset);
    if (test==8) { xy_stride=2049; BIND(4,1,&vb,&xy_stride,&xy_offset); ARRAY(2,1,1); }
    if (test && !packed) return 9;
    object* read[3];
    u32 s[3],o[3],topo;
    GET(29,3,read,s,o);
    if (read[0] || read[1]!=matrices || read[2]!=palette || s[0] || s[1]!=stride[0] || s[2]!=4 ||
        o[0] || o[1]!=offset[0] || o[2] || DROP(read[1])!=2 || DROP(read[2])!=2) return 10;
    GET(4,1,0,s,o);
    SLOT(get_object,context,78)(context,&other);
    SLOT(get_topology,context,83)(context,&topo);
    if (*s!=xy_stride || *o!=xy_offset || topo!=4 || other!=layout_obj || DROP(other)!=2) return 11;
    // Leave the IA as the sole owner until ClearState.
    if (DROP(vb)!=1 || DROP(ib)!=1 || DROP(matrices)!=1 || DROP(palette)!=1) return 12;
    // Swapping streams must retain the full new range before releasing
    // old references. No guest reference now pins either of these buffers.
    object* swapped[]={palette,matrices};
    BIND(30,2,swapped,stride,offset);
    GET(30,2,read,0,0);
    if (read[0]!=palette || read[1]!=matrices || DROP(read[0])!=1 || DROP(read[1])!=1) return 18;
    BIND(30,2,buffers,stride,offset);
    SLOT(clear,context,50)(context,rtv,clear_color);
    DRAW(8,1,-1,1);
    ARRAY(8,1,9);
    if (!verify(0)) return 13;
    SLOT(ia,context,17)(context,fixed);
    ARRAY(4,1,13);
    if (!verify(1)) return 14;
    SLOT(reset,context,110)(context);
    GET(29,3,read,s,o);
    if (read[0] || read[1] || read[2] || s[1] || s[2] || o[1] || o[2]) return 15;
    if (DROP(layout_obj) || DROP(fixed) || DROP(vs) || DROP(ps) || DROP(constants) ||
        DROP(rtv) || DROP(rt) || DROP(stage) || DROP(context) || DROP(device)) return 16;
    return PRINT("D3D11 instancing verified 8192 pixels\n") ? 0 : 17;
}
