// Vertex constants move and resize the same indexed quad on every frame.
// Pixel constants tint it. Append mirrored UVs without discarding the first
// vertex range, then partially replace the middle of the sampled texture.
#include "quad.h"
int _fltused;

typedef struct { u32 left,top,front,right,bottom,back; } box;
typedef void (*update)(object*,object*,u32,const box*,const void*,u32,u32);
#define UPDATE(dst,rect,src,pitch) SLOT(update,context,48)(context,dst,0,rect,src,pitch,0)
#define MAP(dst,mode,result) SLOT(map_fn,context,14)(context,dst,0,mode,0,result)
#define UNMAP(dst) SLOT(unmap,context,15)(context,dst,0)

static program transform={
    HEADER(43),{2,8,{{56,0,0,3,0,0xf0f},{72,0,0,3,1,0xf0f}},"POSITION","TEXCOORD"},
    OUTPUT,{2,8,{{56,0,1,3,0,15},{72,0,0,3,1,15}},"SV_Position","TEXCOORD"},
    0x52444853,172,{
        0x10040,43,
        0x04000059,0x208e46,3,2, // dcl_constantbuffer cb3[2], immediateIndexed
        0x0300005f,0x1010f2,0, 0x0300005f,0x1010f2,1,
        0x04000067,0x1020f2,0,1, 0x03000065,0x1020f2,1,
        0x02000068,1, // dcl_temps 1
        0x08000038,0x1000f2,0,0x101e46,0,0x208e46,3,0, // mul r0,v0,cb3[0]
        0x08000000,0x1020f2,0,0x100e46,0,0x208e46,3,1, // add o0,r0,cb3[1]
        0x05000036,0x1020f2,1,0x101e46,1,
        0x0100003e
    }
};
static program shade={
    HEADER(39),{1,8,{{56,0,0,3,1,0xf0f}},"TEXCOORD"},
    OUTPUT,{1,8,{{56,0,64,3,0,15}},"SV_Target"},
    0x52444853,156,{
        0x40,39,
        0x04000059,0x208e46,1,1,
        0x0300005a,0x106000,1, 0x04001858,0x107000,2,0x5555,
        0x03001062,0x1010f2,1, 0x03000065,0x1020f2,0,
        0x02000068,1,
        0x09000045,0x1000f2,0,0x101e46,1,0x107e46,2,0x106000,1,
        0x08000038,0x1020f2,0,0x100e46,0,0x208e46,1,0, // mul o0,r0,cb1[0]
        0x0100003e
    }
};

static const buffer vertex_store={9*32,2,1,0x10000};
static const buffer vertex_constants={32,2,4,0x10000};
static const buffer pixel_constants={16,0,4};
static const buffer mutable_indices={sizeof(indices16),0,2};
static const buffer malformed[]={
    {17,0,4},         // not a vector multiple
    {65552,0,4},      // beyond 4096 vectors
    {16,0,5},         // mixed VB and constant bindings
    {16,2,4},         // missing dynamic CPU write permission
    {16,0,4,0x10000}, // CPU write on a default resource
    {16,1,4}          // immutable without initial data
};
static const texture target_desc={64,48,1,1,28,1,0,0,0x20};
static const texture staging_desc={64,48,1,1,28,1,0,3,0,0x20000};
static const texture image_desc={4,4,1,1,28,1,0,0,8};
static const viewport port={0,0,64,48,0,1};
static const sampler nearest={0,3,3,3,0,1,1,{0},0,16};
static const float black[]={0,0,0,1};
static const float motion[][8]={
    {.5f,.5f,1,1,-.5f,.5f,0,0},
    {.5f,.5f,1,1,.5f,-.5f,0,0},
    {.25f,.25f,1,1,0,0,0,0},
    {.25f,.5f,1,1,-.25f,0,0,0}
};
static const float tint[][4]={
    {1,1,1,1},{.5f,1,.5f,1},{1,.5f,.25f,1},{.25f,.5f,1,1}
};
static const box change={1,1,0,3,3,1},empty={1,1,0,1,3,1},partial={0,0,0,4,1,1};
static const box tail={4,0,0,sizeof(indices16),1,1},overrun={4,0,0,sizeof(indices16)+1,1,1};
static const u32 patch[2][3]={
    {0xff4080c0,0xff4080c0,0xffff00ff},
    {0xff4080c0,0xff4080c0,0xffff00ff}
};
static u32 texels[16];
static const initial image_data={texels,16,64};
static object *device,*context,*vb,*ib,*layout_obj,*vs,*ps,*rt,*rtv,*image,*view,*sample,*stage;
static object *vertex_cb,*pixel_cb,*other;

static int write_vertices(u32 mirrored) {
    mapping m;
    if (MAP(vb,mirrored?5:4,&m) || !m.data) return 0;
    float* base=(float*)m.data+(mirrored?5:1)*8;
    for (u32 i=0;i<4;++i) {
        float* v=base+i*8;
        v[0]=(i&1)?1:-1; v[1]=(i&2)?-1:1;
        v[2]=.5f; v[3]=1;
        v[4]=((i&1)^mirrored)?1:0; v[5]=(i&2)?1:0;
        v[6]=0; v[7]=1;
    }
    UNMAP(vb);
    return 1;
}

static int verify(mapping map,u32 frame) {
    // Precomputed screen rectangles, independent of the shader's NDC math.
    static const u32 places[][4]={{0,0,32,24},{32,24,32,24},{24,18,16,12},{16,12,16,24}};
    static const u32 shifts[][3]={{0,0,0},{1,0,1},{0,1,2},{2,1,0}};
    const u32* region=places[frame];
    for (u32 y=0;y<48;++y) {
        const u32* row=(const u32*)((u8*)map.data+y*map.row);
        for (u32 x=0;x<64;++x) {
            u32 rgb=0;
            if (x-region[0]<region[2] && y-region[1]<region[3]) {
                u32 u=(x-region[0])*4/region[2],v=(y-region[1])*4/region[3];
                if (frame&1) u=3-u;
                u32 r=16+32*u,g=48+32*v,b=224-16*u-16*v;
                if (frame>=2 && u>=1 && u<=2 && v>=1 && v<=2) {
                    r=192; g=128; b=64;
                }
                rgb=(r>>shifts[frame][0])|((g>>shifts[frame][1])<<8)|((b>>shifts[frame][2])<<16);
            }
            if (row[x]!=(0xff000000|rgb)) return 0;
        }
    }
    return 1;
}

int entry(u32 test) {
    if (D3D11CreateDevice(0,1,0,0,0,0,7,&device,0,&context)) return 1;
    make create=SLOT(make,device,3);
    for (u32 i=0;i<sizeof(malformed)/sizeof(*malformed);++i)
        if (!create(device,&malformed[i],0,&other) || other) return 2;
    if (create(device,&vertex_store,0,&vb) || create(device,&vertex_constants,0,&vertex_cb) ||
        create(device,&pixel_constants,0,&pixel_cb) || create(device,&mutable_indices,0,&ib)) return 3;
    shader compile=SLOT(shader,device,12);
    transform.words[5]=1; // cb3[1] falls beyond a single-vector declaration
    if (!compile(device,&transform.magic,transform.size,0,&other) || other) return 4;
    transform.words[5]=2;
    transform.words[20]=0; // zero temporaries
    if (!compile(device,&transform.magic,transform.size,0,&other) || other) return 5;
    transform.words[20]=2;
    transform.words[33]=1; // read undefined r1
    if (!compile(device,&transform.magic,transform.size,0,&other) || other) return 5;
    transform.words[33]=0;
    transform.words[20]=1;
    if (compile(device,&transform.magic,transform.size,0,&vs) ||
        SLOT(shader,device,15)(device,&shade.magic,shade.size,0,&ps) ||
        SLOT(make_layout,device,11)(device,layout,2,&transform.magic,transform.size,&layout_obj)) return 6;
    for (u32 y=0;y<4;++y) for (u32 x=0;x<4;++x)
        texels[4*y+x]=0xff000000|(16+32*x)|((48+32*y)<<8)|((224-16*x-16*y)<<16);
    if (TEXTURE(target_desc,0,rt) || TEXTURE(staging_desc,0,stage) ||
        TEXTURE(image_desc,&image_data,image) || SLOT(make,device,9)(device,rt,0,&rtv) ||
        SRV(image,0,view) || SAMPLER(&nearest,sample)) return 7;
    UPDATE(ib,test==5?&overrun:&tail,indices16+2,0);
    if (test==6) UPDATE(image,&change,patch,7);
    if (test==7) UPDATE(vb,0,motion,0);
    mapping bad;
    if (!MAP(vertex_cb,5,&bad) || !MAP(pixel_cb,4,&bad) || !MAP(vb,1,&bad) ||
        !MAP(ib,4,&bad) || !write_vertices(0)) return 8;
    u32 stride=32,offset=0;
    SLOT(ia,context,17)(context,layout_obj);
    SLOT(vertex_buffer,context,18)(context,0,1,&vb,&stride,&offset);
    SLOT(index_buffer,context,19)(context,ib,57,2);
    SLOT(topology,context,24)(context,4);
    SLOT(bind,context,11)(context,vs,0,0);
    SLOT(bind,context,9)(context,ps,0,0);
    SLOT(set,context,8)(context,2,1,&view);
    SLOT(set,context,10)(context,1,1,&sample);
    SLOT(set,context,7)(context,3,1,&vertex_cb);
    if (test==3) {
        if (!mapped_constants_for_draw(device,context,16,1)) return 8;
    } else SLOT(set,context,16)(context,1,1,&pixel_cb);
    if (!test) {
        SLOT(set,context,72)(context,3,1,&other);
        if (other!=vertex_cb || !DROP(other)) return 9;
        SLOT(set,context,77)(context,1,1,&other);
        if (other!=pixel_cb || !DROP(other)) return 10;
    }
    SLOT(target,context,33)(context,1,&rtv,0);
    SLOT(set_viewport,context,44)(context,1,&port);
    for (u32 frame=0;frame<4;++frame) {
        if (frame==1 && !write_vertices(1)) return 11;
        if (frame==2) UPDATE(image,&change,patch,12);
        UPDATE(image,&empty,0,0); // empty region must not read the source
        UPDATE(pixel_cb,test==4?&partial:0,tint[frame],0);
        mapping map;
        if (MAP(vertex_cb,4,&map) || !map.data || !MAP(vertex_cb,4,&bad)) return 12;
        for (u32 i=0;i<8;++i) ((float*)map.data)[i]=motion[frame][i];
        if (test!=2) UNMAP(vertex_cb);
        if (test==1 && MAP(vb,4,&bad)) return 12;
        if (!test) SLOT(clear,context,50)(context,rtv,black);
        SLOT(indexed,context,12)(context,6,1,(frame&1)?5:1);
        if (test) return 13;
        SLOT(copy,context,47)(context,stage,rt);
        if (MAP(stage,1,&map) || !verify(map,frame)) return 14+frame;
        UNMAP(stage);
    }
    if (!DROP(vertex_cb) || !DROP(pixel_cb) || !DROP(vb)) return 18;
    SLOT(reset,context,110)(context);
    SLOT(set,context,72)(context,3,1,&other);
    if (other || DROP(ib) || DROP(vs) || DROP(ps) || DROP(layout_obj) || DROP(view) ||
        DROP(image) || DROP(sample) || DROP(rtv) || DROP(rt) || DROP(stage) ||
        DROP(context) || DROP(device)) return 19;
    return PRINT("DXBC animated constants verified 12288 pixels\n") ? 0 : 20;
}
