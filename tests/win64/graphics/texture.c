// Owned Win64 ABI and unsigned SM4 containers, without a Windows SDK or
// shader compiler. The pixel oracle works in exact eighth-texel units.
#include "api.h"

typedef struct object { void** vtable; } object;
typedef struct { u32 width,height,mips,layers,format,samples,quality,usage,bind,cpu,misc; } texture;
typedef struct { u32 size,usage,bind,cpu,misc,stride; } buffer;
typedef struct { const void* data; u32 pitch,slice; } initial;
typedef struct { const char* name; u32 index,format,slot,offset,classification,step; } element;
typedef struct { float left,top,width,height,near_z,far_z; } viewport;
typedef struct { void* data; u32 row,depth; } mapping;
typedef struct {
    u32 filter,u,v,w; float bias; u32 anisotropy,comparison;
    float border[4],minimum,maximum;
} sampler;
typedef struct { u32 format,dimension,first,levels,unused[2]; } srv;
_Static_assert(sizeof(sampler)==52 && sizeof(srv)==24 && sizeof(element)==32,"D3D11 wire formats");

IMPORT u32 D3D11CreateDevice(void*,u32,void*,u32,const u32*,u32,u32,object**,u32*,object**);
typedef u32 (*make)(object*,const void*,const void*,object**);
typedef u32 (*make_sampler)(object*,const sampler*,object**);
typedef u32 (*shader)(object*,const u32*,u64,void*,object**);
typedef u32 (*make_layout)(object*,const element*,u32,const u32*,u64,object**);
typedef void (*bind)(object*,object*,object**,u32);
typedef void (*set)(object*,u32,u32,object**);
typedef void (*ia)(object*,object*);
typedef void (*vertex_buffer)(object*,u32,u32,object**,const u32*,const u32*);
typedef void (*index_buffer)(object*,object*,u32,u32);
typedef void (*get_index)(object*,object**,u32*,u32*);
typedef void (*topology)(object*,u32);
typedef void (*target)(object*,u32,object**,object*);
typedef void (*set_viewport)(object*,u32,const viewport*);
typedef void (*indexed)(object*,u32,u32,int);
typedef void (*clear)(object*,object*,const float*);
typedef void (*copy)(object*,object*,object*);
typedef u32 (*map_fn)(object*,object*,u32,u32,u32,mapping*);
typedef void (*unmap)(object*,object*,u32);
typedef u32 (*count)(object*);
typedef void (*reset)(object*);
typedef void (*describe)(object*,void*);
#define SLOT(kind,obj,i) ((kind)(obj)->vtable[i])
#define DROP(obj) SLOT(count,obj,2)(obj)
#define BUFFER(which,data,out) SLOT(make,device,3)(device,&which,&data,&out)
#define TEXTURE(which,data,out) SLOT(make,device,5)(device,&which,data,&out)
#define SRV(resource,desc,out) SLOT(make,device,7)(device,resource,desc,&out)
#define SAMPLER(desc,out) SLOT(make_sampler,device,23)(device,desc,&out)

typedef struct { u32 name,index,system,type,reg,mask; } semantic;
typedef struct { u32 count,offset; semantic records[2]; char a[16],b[16]; } signature;
typedef struct {
    u32 magic,digest[4],version,size,parts,offset[3];
    u32 isgn,ilen; signature input;
    u32 osgn,olen; signature output;
    u32 shdr,slen,words[26];
} program;
_Static_assert(sizeof(signature)==88 && __builtin_offsetof(program,words)==244,"DXBC offsets");
#define HEADER(n) 0x43425844,{0},1,244+4*(n),3,{44,140,236},0x4e475349,88
#define OUTPUT 0x4e47534f,88
static const program vertex={
    HEADER(26),{2,8,{{56,0,0,3,0,0xf0f},{72,0,0,3,1,0xf0f}},"POSITION","TEXCOORD"},
    OUTPUT,{2,8,{{56,0,1,3,0,15},{72,0,0,3,1,15}},"SV_Position","TEXCOORD"},
    0x52444853,104,{
        0x10040,26,
        0x0300005f,0x1010f2,0, 0x0300005f,0x1010f2,1,
        0x04000067,0x1020f2,0,1, 0x03000065,0x1020f2,1,
        0x05000036,0x1020f2,0,0x101e46,0,
        0x05000036,0x1020f2,1,0x101e46,1,
        0x0100003e
    }
};
static program pixel={
    HEADER(25),{1,8,{{56,0,0,3,1,0xf0f}},"TEXCOORD"},
    OUTPUT,{1,8,{{56,0,64,3,0,15}},"SV_Target"},
    0x52444853,100,{
        0x40,25,
        0x0300005a,0x106000,1,                    // dcl_sampler s1, mode_default
        0x04001858,0x107000,2,0x5555,             // dcl_resource_texture2d (float4) t2
        0x03001062,0x1010f2,1, 0x03000065,0x1020f2,0,
        0x09000045,0x1020f2,0,0x101e46,1,0x107e46,2,0x106000,1, // sample o0,v1,t2,s1
        0x0100003e
    }
};
static const float vertices[][8]={
    {0}, // signed base vertex and the index offset must both be honored
    {-1,1,.5f,1,-.5f,-.5f,0,0},{1,1,.5f,1,1.5f,-.5f,0,0},
    {-1,-1,.5f,1,-.5f,1.5f,0,0},{1,-1,.5f,1,1.5f,1.5f,0,0}
};
static const u16 indices16[]={0xffff,0xffff,0,1,2,2,1,3};
static const u32 indices32[]={~0u,~0u,2,3,4,4,3,5};
static const buffer vdesc={sizeof(vertices),1,1},i16={sizeof(indices16),1,2},i32={sizeof(indices32),1,2};
static const initial vdata={vertices},data16={indices16},data32={indices32};
static const element layout[]={{"POSITION",0,2,0,0,0,0},{"TEXCOORD",0,2,0,16,0,0}};
static const texture target_desc={64,48,1,1,28,1,0,0,0x28};
static const texture staging_desc={64,48,1,1,28,1,0,3,0,0x20000};
static const texture image_desc={4,4,1,1,28,1,0,1,8};
static const viewport ports[]={{4,8,32,32,0,1},{16,8,32,32,0,1},{28,8,32,32,0,1}};
static const float clear_color[]={0,0,0,1};
static sampler state={0,3,3,3,0,1,1,{0},0,16},observed;
static srv view_desc={28,4,0,1},observed_view;
static u32 texels[4][6]; // two poison texels of padding on every row
static const initial image_data={texels,24,96};
static object *device,*context,*vb,*ib16,*ib32,*inputs,*vs,*ps,*rt,*rtv,*stage,*image,*view,*sample,*other;

static u32 coord(u32 local,u32 pass) {
    // Texture coordinates range from -0.5 to 1.5. Point filtering selects
    // floor(4*uv). Linear filtering measures from the first texel center.
    if (pass==1) return ((local/4+2)%4)*8;
    if (pass==0) return local<8 ? 0 : local>=24 ? 24 : (local/4-2)*8;
    u32 p=2*local+1;
    return p<20 ? 0 : p>44 ? 24 : p-20;
}

static int verify(mapping map,u32 pass) {
    u32 left=4+12*pass;
    for (u32 y=0;y<48;++y) {
        const u32* row=(const u32*)((u8*)map.data+y*map.row);
        for (u32 x=0;x<64;++x) {
            u32 expected=0xff000000;
            if (x>=left && x<left+32 && y>=8 && y<40) {
                u32 u=coord(x-left,pass),v=coord(y-8,pass);
                expected|=(16+6*u)|((16+6*v)<<8)|((224-3*u-2*v)<<16);
            }
            if (row[x]!=expected) return 0;
        }
    }
    return 1;
}

int entry(u32 test) {
    if (D3D11CreateDevice(0,1,0,0,0,0,7,&device,0,&context)) return 1;
    if (BUFFER(vdesc,vdata,vb) || BUFFER(i16,data16,ib16) || BUFFER(i32,data32,ib32)) return 2;
    if (SLOT(shader,device,12)(device,&vertex.magic,vertex.size,0,&vs) ||
        SLOT(make_layout,device,11)(device,layout,2,&vertex.magic,vertex.size,&inputs)) return 3;
    shader make_pixel=SLOT(shader,device,15);
    pixel.words[21]=3; // undeclared texture slot
    if (!make_pixel(device,&pixel.magic,pixel.size,0,&other) || other) return 4;
    pixel.words[21]=2;
    pixel.words[23]=8; // beyond the declared sampler set
    if (!make_pixel(device,&pixel.magic,pixel.size,0,&other) || other) return 5;
    pixel.words[23]=1;
    if (make_pixel(device,&pixel.magic,pixel.size,0,&ps)) return 6;
    for (u32 y=0;y<4;++y) for (u32 x=0;x<6;++x)
        texels[y][x]=x<4 ? 0xff000000|(16+48*x)|((16+48*y)<<8)|((224-24*x-16*y)<<16) : 0xffff00ff;
    if (TEXTURE(target_desc,0,rt) || TEXTURE(staging_desc,0,stage) ||
        TEXTURE(image_desc,&image_data,image) || SLOT(make,device,9)(device,rt,0,&rtv)) return 7;
    view_desc.first=1;
    if (!SRV(image,&view_desc,other) || other || !SRV(stage,0,other) || other) return 8;
    view_desc.first=0;
    state.filter=0x80; // comparison sampling is outside this shader profile
    if (!SAMPLER(&state,other) || other) return 9;
    if (SRV(image,&view_desc,view) || SRV(rt,0,other)) return 10;
    SLOT(describe,view,8)(view,&observed_view);
    if (observed_view.format!=28 || observed_view.dimension!=4 || observed_view.levels!=1) return 11;
    u32 stride=32,offset=0;
    SLOT(ia,context,17)(context,inputs);
    SLOT(vertex_buffer,context,18)(context,0,1,&vb,&stride,&offset);
    SLOT(topology,context,24)(context,4);
    SLOT(bind,context,11)(context,vs,0,0);
    SLOT(bind,context,9)(context,ps,0,0);
    // Output binding must remove aliases of its texture from PS inputs.
    SLOT(set,context,8)(context,2,1,&other);
    SLOT(target,context,33)(context,1,&rtv,0);
    if (DROP(other) || SRV(rt,0,other)) return 12;
    SLOT(set,context,8)(context,2,1,&other);
    if (DROP(other)) return 24;
    SLOT(set,context,73)(context,2,1,&other);
    if (other) return 13;
    SLOT(set,context,8)(context,2,1,&view);
    SLOT(set,context,73)(context,2,1,&other);
    if (other!=view || !DROP(other) || !DROP(view) || !DROP(image) || !DROP(vb) ||
        !DROP(inputs) || !DROP(ps) || !DROP(vs)) return 14;
    for (u32 pass=0;pass<3;++pass) {
        state.u=state.v=pass==1?1:3;
        state.filter=pass==2?0x15:0;
        if (SAMPLER(&state,sample) || SAMPLER(&state,other) || other!=sample || DROP(other)!=1) return 15;
        SLOT(describe,sample,7)(sample,&observed);
        if (observed.u!=state.u || observed.v!=state.v || observed.filter!=state.filter) return 16;
        SLOT(set,context,10)(context,1,1,&sample);
        SLOT(set,context,75)(context,1,1,&other);
        if (other!=sample || !DROP(other) || !DROP(sample)) return 17;
        u32 type=pass==1?42:57,skip=pass==1?4:2;
        object* selected=pass==1?ib32:ib16;
        SLOT(index_buffer,context,19)(context,selected,type,skip);
        u32 actual_type=0,actual_skip=0;
        SLOT(get_index,context,80)(context,&other,&actual_type,&actual_skip);
        if (other!=selected || type!=actual_type || skip!=actual_skip || !DROP(other)) return 18;
        SLOT(set_viewport,context,44)(context,1,&ports[pass]);
        // Deliberately invalid fetches must stop before any Metal command,
        // including a clear. An unbound sampler is also outside this profile.
        if (test>=1 && test<=4) {
            if (test==4) {
                object* empty=0;
                SLOT(set,context,10)(context,1,1,&empty);
            }
            SLOT(indexed,context,12)(context,test==1?7:6,1,test==2?-1:test==3?2:1);
            return 25;
        }
        SLOT(clear,context,50)(context,rtv,clear_color);
        for (u32 repeat=0;repeat<(test==5?16:1);++repeat)
            SLOT(indexed,context,12)(context,6,1,pass==1?-1:1);
        SLOT(copy,context,47)(context,stage,rt);
        mapping map;
        if (SLOT(map_fn,context,14)(context,stage,0,1,0,&map) ||
            !map.data || map.row<64*4 || !verify(map,pass)) return 19+pass;
        SLOT(unmap,context,15)(context,stage,0);
    }
    SLOT(reset,context,110)(context);
    if (DROP(ib16) || DROP(ib32) || DROP(rtv) || DROP(stage) || DROP(rt) ||
        DROP(context) || DROP(device)) return 22;
    return PRINT("D3D11 indexed texture verified 9216 pixels\n") ? 0 : 23;
}
