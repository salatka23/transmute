// Two textured layers over a blue clear. Use both raw BGRA8 staging reads
// and guest COLORREF reads after Present to check the full image.
#include "quad.h"
int _fltused;

typedef struct { u32 first; u16 second,third; u8 rest[8]; } iid;
typedef struct {
    u32 width,height,numerator,denominator,format,scanline,scaling;
    u32 samples,quality,usage,buffers;
    handle window;
    int windowed;
    u32 effect,flags;
} chain_desc;
typedef struct {
    u32 enabled,source,destination,operation,alpha_source,alpha_destination,alpha_operation;
    u8 mask,pad[3];
} blend_target;
typedef struct { u32 coverage,independent; blend_target targets[8]; } blend;
_Static_assert(sizeof(blend)==264 && sizeof(blend_target)==32 && sizeof(chain_desc)==72,"D3D11 blend ABI");

IMPORT u32 D3D11CreateDeviceAndSwapChain(void*,u32,void*,u32,const u32*,u32,u32,const chain_desc*,
                                         object**,object**,u32*,object**);
IMPORT handle CreateWindowExW(u32,const u16*,const u16*,u32,int,int,int,int,handle,handle,handle,handle);
IMPORT int DestroyWindow(handle);
IMPORT int IsWindowVisible(handle);
IMPORT handle GetDC(handle);
IMPORT int ReleaseDC(handle,handle);
IMPORT u32 GetPixel(handle,int,int);
typedef u32 (*make_blend)(object*,const blend*,object**);
typedef void (*set_blend)(object*,object*,const float*,u32);
typedef void (*get_blend)(object*,object**,float*,u32*);
typedef u32 (*get_buffer)(object*,u32,const iid*,object**);
typedef u32 (*present)(object*,u32,u32);
#define BLEND(desc,out) SLOT(make_blend,device,20)(device,&desc,&out)
#define SET(obj,factor,mask) SLOT(set_blend,context,35)(context,obj,factor,mask)
#define DRAW() SLOT(indexed,context,12)(context,6,1,1)

static const iid texture_iid={0x6f15aaf2,0xd208,0x4e89,{0x9a,0xb4,0x48,0x95,0x35,0xd3,0x4f,0x9c}};
static chain_desc desc={32,24,0,1,87,0,0,1,0,0x20,1,0,1,0,0};
static const blend translucent={0,0,{{1,5,6,1,2,6,1,15}}};  // source alpha over destination
static const blend tint={0,0,{{1,14,15,1,2,1,1,6}}};        // only green + blue writable
static blend invalid={0,0,{{1,16,6,1,2,6,1,15}}},observed;
static float factors[4];
static u32 mask;
static const float coefficient[]={.25f,.5f,1,1},background[]={0,0,1,1};
static const viewport large={0,0,32,24,0,1},small={8,4,16,16,0,1};
static const texture staging_desc={32,24,1,1,87,1,0,3,0,0x20000};
static const texture image_desc={4,4,1,1,28,1,0,1,8};
static const sampler repeating={0,1,1,1,0,1,1,{0},0,16};
static u32 texels[16];
static const initial image_data={texels,16,64};
static object *device,*context,*chain,*rt,*rtv,*image,*view,*sample,*stage,*alpha,*constant,*other;
static handle hwnd,dc;

static u32 expected(u32 x,u32 y,u32 pass) {
    // At 32 x 24 each texel occupies 4 x 3 pixels over two repeats.
    // Channel multiples of three make alpha n/3 exact in UNORM8.
    u32 u=(x/4+2)%4,v=(y/3+2)%4,n=(u+2*v)%4;
    u32 r=(30+36*u)*n/3;
    u32 g=(48+36*v)*n/3;
    u32 b=((210-12*u-18*v)*n+255*(3-n))/3;
    if (pass && x>=8 && x<24 && y>=4 && y<20) {
        u=((x-8)/2+2)%4;
        v=((y-4)/2+2)%4;
        // The tint layer ignores its alpha and preserves destination red.
        g=(g+48+36*v)/2;
        b=210-12*u-18*v;
    }
    return r|(g<<8)|(b<<16);
}

static int verify(u32 pass) {
    mapping map;
    SLOT(copy,context,47)(context,stage,rt);
    if (SLOT(map_fn,context,14)(context,stage,0,1,0,&map) || !map.data || map.row<128) return 0;
    for (u32 y=0;y<24;++y) {
        const u32* row=(const u32*)((u8*)map.data+y*map.row);
        for (u32 x=0;x<32;++x) {
            u32 rgb=expected(x,y,pass);
            u32 bgra=0xff000000|(rgb>>16)|(rgb&0xff00)|((rgb&255)<<16);
            if (row[x]!=bgra) return 0;
        }
    }
    SLOT(unmap,context,15)(context,stage,0);
    if (SLOT(present,chain,8)(chain,0,0)) return 0;
    for (u32 y=0;y<24;++y) for (u32 x=0;x<32;++x)
        if (GetPixel(dc,x,y)!=expected(x,y,pass)) return 0;
    return !IsWindowVisible(hwnd);
}

int entry(void) {
    hwnd=CreateWindowExW(0,W("STATIC"),W("Composition"),0x80000000,0,0,32,24,0,0,GetModuleHandleW(0),0);
    if (!hwnd || !(dc=GetDC(hwnd))) return 1;
    desc.window=hwnd;
    if (D3D11CreateDeviceAndSwapChain(0,1,0,0x20,0,0,7,&desc,&chain,&device,0,&context)) return 2;
    if (!BLEND(invalid,other) || other) return 3;
    invalid.targets[0].source=5;
    invalid.targets[0].alpha_source=3; // RGB factors are invalid for alpha
    if (!BLEND(invalid,other) || other) return 4;
    if (BLEND(translucent,alpha) || BLEND(tint,constant) || BLEND(tint,other) ||
        other!=constant || DROP(other)!=1) return 5;
    SLOT(describe,constant,7)(constant,&observed);
    if (observed.targets[0].source!=14 || observed.targets[0].destination!=15 ||
        observed.targets[0].mask!=6) return 6;
    SLOT(get_blend,context,91)(context,&other,factors,&mask);
    if (other || mask!=~0u || factors[0]!=1 || factors[3]!=1) return 7;
    object *vb,*ib,*vs,*ps,*inputs;
    if (SLOT(shader,device,12)(device,&vertex.magic,vertex.size,0,&vs) ||
        SLOT(shader,device,15)(device,&pixel.magic,pixel.size,0,&ps) ||
        SLOT(make_layout,device,11)(device,layout,2,&vertex.magic,vertex.size,&inputs) ||
        BUFFER(vdesc,vdata,vb) || BUFFER(i16,data16,ib)) return 8;
    for (u32 y=0;y<4;++y) for (u32 x=0;x<4;++x) {
        u32 a=85*((x+2*y)%4);
        texels[4*y+x]=(30+36*x)|((48+36*y)<<8)|((210-12*x-18*y)<<16)|(a<<24);
    }
    if (SLOT(get_buffer,chain,9)(chain,0,&texture_iid,&rt) ||
        SLOT(make,device,9)(device,rt,0,&rtv) || TEXTURE(staging_desc,0,stage) ||
        TEXTURE(image_desc,&image_data,image) || SRV(image,0,view) || SAMPLER(&repeating,sample)) return 9;
    u32 stride=32,offset=0;
    SLOT(ia,context,17)(context,inputs);
    SLOT(vertex_buffer,context,18)(context,0,1,&vb,&stride,&offset);
    SLOT(index_buffer,context,19)(context,ib,57,2);
    SLOT(topology,context,24)(context,4);
    SLOT(bind,context,11)(context,vs,0,0);
    SLOT(bind,context,9)(context,ps,0,0);
    SLOT(set,context,8)(context,2,1,&view);
    SLOT(set,context,10)(context,1,1,&sample);
    if (!DROP(vb) || !DROP(ib) || !DROP(vs) || !DROP(ps) || !DROP(inputs) ||
        !DROP(view) || !DROP(image) || !DROP(sample)) return 10;
    for (u32 pass=0;pass<2;++pass) {
        SLOT(target,context,33)(context,1,&rtv,0);
        SLOT(clear,context,50)(context,rtv,background);
        SLOT(set_viewport,context,44)(context,1,&large);
        SET(alpha,0,~0u);
        DRAW();
        if (pass) {
            SET(constant,coefficient,~0u);
            SLOT(get_blend,context,91)(context,&other,factors,&mask);
            if (other!=constant || mask!=~0u || factors[0]!=.25f || factors[1]!=.5f ||
                !DROP(other) || !DROP(constant)) return 11;
            SLOT(set_viewport,context,44)(context,1,&small);
            DRAW();
            // The one sample per pixel is disabled. A broken mask would
            // replace the center region with unblended texels here.
            SET(0,0,0);
            DRAW();
        }
        if (!verify(pass)) return 12+pass;
    }
    SLOT(reset,context,110)(context);
    SLOT(get_blend,context,91)(context,&other,factors,&mask);
    if (other || mask!=~0u || factors[0]!=1 || factors[1]!=1) return 14;
    if (DROP(alpha) || DROP(stage) || DROP(rtv) || !DROP(rt) ||
        DROP(chain) || DROP(context) || DROP(device)) return 15;
    if (!ReleaseDC(hwnd,dc) || !DestroyWindow(hwnd)) return 16;
    return PRINT("DXGI textured blend verified 1536 pixels\n") ? 0 : 17;
}
