// Owned compressed color blocks. Endpoints, selectors, channel order and
// expected RGBA8 output are calculated independently for every texel.
#include "quad.h"
int _fltused;

typedef struct { u32 x,y,z,r,b,end; } box;
typedef void (*update)(object*,object*,u32,const box*,const void*,u32,u32);
typedef void (*copy_region)(object*,object*,u32,u32,u32,u32,object*,u32,const box*);
typedef u32 (*check_format)(object*,u32,u32*);
static const u32 formats[]={71,72,74,75,77,78,80,81,83,84,98,99};
static const u32 parents[]={70,70,73,73,76,76,79,79,82,82,97,97};
_Static_assert(sizeof(parents)==sizeof(formats),"BC typeless parents");
static const u32 linear[]={0,13,55,134};
static u8 source[4][70],patch[16];
static int wide_bc3;
static initial mip_data[4];
static const box bottom_right={4,4,0,8,8,1},bad_rect={1,0,0,4,4,1};
static const box partial={0,0,0,6,4,1};
static const sampler nearest={0,3,3,3,0,1,1,{0},0,16};
static const viewport port={0,0,8,8,0,1};
static const float positions[][8]={
    {0}, {-1,1,.5f,1,0,0,0,0},{1,1,.5f,1,1,0,0,0},
    {-1,-1,.5f,1,0,1,0,0},{1,-1,.5f,1,1,1,0,0}
};
static const initial vd={positions};
static const texture target_desc={8,8,1,1,28,1,0,0,0x20};
static const texture read_desc={8,8,1,1,28,1,0,3,0,0x20000};
static object *device,*context,*vb,*ib,*vs,*ps,*inputs,*point,*rt,*rtv,*back,*other,*none;
#define BIND(sh) SLOT(set,context,8)(context,2,1,&sh)
#define UPDATE(rect,pitch) SLOT(update,context,48)(context,image,0,rect,patch,pitch,0)
#define REGION(x,y,rect) SLOT(copy_region,context,46)(context,read,0,x,y,0,image,0,rect)

static int small(u32 fmt) { return fmt==71 || fmt==72 || fmt==80 || fmt==81; }

static void ramp(u8* p,u32 seed,int is_signed) {
    // BC3 alpha and BC4/BC5 red or green. In the unsigned case,
    // use a 56-to-0 ramp with 8-unit intervals. BC3 hardware may
    // approximate the interpolation weights. This span keeps the
    // independently computed values away from rounding boundaries.
    p[0]=is_signed ? 127 : wide_bc3 ? 224 : 56;
    p[1]=is_signed ? 129 : 0;
    u64 index=0;
    for (u32 i=0;i<16;++i) index|=(u64)((seed+i)&(is_signed?1:7))<<(3*i);
    for (u32 i=0;i<6;++i) p[2+i]=(u8)(index>>(8*i));
}

static void encode(u8* p,u32 fmt,u32 seed) {
    if (fmt>=98) {
        // BC7 mode 6. Write two identical seven-bit endpoints with
        // zero p-bits, so all indices select exactly the same color.
        for (u32 i=0;i<16;++i) p[i]=0;
        p[0]=64;
        u32 channel[4]={(seed&3)*32,64,96,20};
        for (u32 c=0;c<8;++c) for (u32 i=0;i<7;++i) {
            u32 bit=7+c*7+i;
            p[bit/8]|=(u8)(((channel[c/2]>>i)&1)<<(bit%8));
        }
        return;
    }
    if (fmt>=80) {
        ramp(p,seed,fmt==81 || fmt==84);
        if (fmt>=83) ramp(p+8,seed+3,fmt==84);
        return;
    }
    if (fmt>=77) { ramp(p,seed,0); p+=8; }
    else if (fmt>=74) {
        for (u32 i=0;i<8;++i) p[i]=(u8)(((2*i+seed)&15)|(((2*i+seed+1)&15)<<4));
        p+=8;
    }
    int transparent=fmt<=72 && (seed&1);
    // RGB565 endpoints. The ascending BC1 pair enables transparency.
    p[0]=transparent?31:0; p[1]=transparent?0:248;
    p[2]=transparent?0:31; p[3]=transparent?248:0;
    for (u32 y=0;y<4;++y)
        p[4+y]=(u8)((((seed+y)&1)?0x11:0x44)*(transparent?3:1));
}

static u32 shade(u32 n,int is_signed) {
    n&=7;
    if (is_signed) return (n&1)?0:255;
    const u32 step=wide_bc3?32:8;
    return n==0 ? 7*step : n==1 ? 0 : (8-n)*step;
}

static u32 expected(u32 fmt,u32 level,u32 x,u32 y) {
    u32 q=(x/4)+2*(y/4),seed=level ? 3+level : q==3 ? 5 : q;
    u32 n=seed+x%4+4*(y%4);
    if (fmt==98) return 0x28c08000|((seed&3)*64);
    if (fmt==99) return 0x28863700|linear[seed&3];
    if (fmt>=80) {
        u32 g=fmt>=83?shade(n+3,fmt==84):0;
        return 0xff000000|(g<<8)|shade(n,fmt==81 || fmt==84);
    }
    int odd=(seed+x+y)&1;
    if (fmt<=72 && (seed&1)) return odd?0:0xffff0000;
    u32 alpha=fmt>=77?shade(n,0):fmt>=74?(n&15)*17:255;
    return (alpha<<24)|(odd?0xff0000:0x0000ff);
}

static int raw(object* read,u32 level,u32 bytes,int copied) {
    mapping m;
    u32 count=level ? 1 : 2;
    if (SLOT(map_fn,context,14)(context,read,level,1,0,&m) || !m.data || m.row<count*bytes) return 0;
    for (u32 y=0;y<count;++y) for (u32 x=0;x<count;++x) {
        const u8* got=(const u8*)m.data+y*m.row+x*bytes;
        const u8* expected_bytes=source[level]+y*mip_data[level].pitch+x*bytes;
        if (!level && ((x==1 && y==1) || (copied && !x && !y))) expected_bytes=patch;
        for (u32 b=0;b<bytes;++b) if (got[b]!=expected_bytes[b]) return 0;
    }
    SLOT(unmap,context,15)(context,read,level);
    return 1;
}

static NOINLINE int mismatch(u32 fmt,u32 level,u32 x,u32 y,u32 wanted,u32 actual) {
    u32 values[]={fmt,level,x,y,wanted,actual};
    char message[6*9];
    for (u32 i=0;i<6;++i) {
        for (u32 j=0;j<8;++j)
            message[9*i+j]="0123456789abcdef"[(values[i]>>(28-4*j))&15];
        message[9*i+8]=i==5?'\n':' ';
    }
    PRINT("BC format mip x y expected actual (hex)\n");
    print_text(message,sizeof(message));
    return 0;
}

static int sample_image(object* image,u32 fmt,u32 level) {
    srv view_desc={fmt,4,level,1};
    object* view;
    mapping map;
    if (SRV(image,&view_desc,view)) return 0;
    BIND(view);
    SLOT(indexed,context,12)(context,6,1,1);
    SLOT(copy,context,47)(context,back,rt);
    if (SLOT(map_fn,context,14)(context,back,0,1,0,&map) || !map.data || map.row<32) return 0;
    for (u32 y=0;y<8;++y) {
        const u32* row=(const u32*)((u8*)map.data+y*map.row);
        for (u32 x=0;x<8;++x) {
            u32 wanted=expected(fmt,level,x>>level,y>>level);
            if (row[x]==wanted) continue;
            // Keep the 224-to-0 ramp as a separate regression. On M1 the
            // first intermediate alpha can be 193 instead of ideal 192.
            // D3D11 Functional Spec §19.5.8 bounds the error, in byte
            // units, by 1+0.03*224. Zero and the RGB endpoints stay exact.
            if (wide_bc3 && (wanted>>24) && !((row[x]^wanted)&0xffffff)) {
                u32 a=row[x]>>24,b=wanted>>24;
                if ((a>b ? a-b : b-a)<=7) continue;
            }
            return mismatch(fmt,level,x,y,wanted,row[x]);
        }
    }
    SLOT(unmap,context,15)(context,back,0);
    BIND(none);
    return !DROP(view);
}

static int exercise(u32 fmt,u32 parent,u32 test) {
    u32 bytes=small(fmt)?8:16;
    object *image,*read;
    texture desc={8,8,4,1,fmt,1,0,0,8},staging={8,8,4,1,fmt,1,0,3,0,0x20000};
    u32 flags=0;
    if (SLOT(check_format,device,29)(device,fmt,&flags) || (flags&0x1320)!=0x1320 || (flags&0x200e000)) return 1;
    if (test==8) {
        desc.format=parent;
        if (SLOT(check_format,device,29)(device,parent,&flags) ||
            (flags&0x100020)!=0x100020 || (flags&0xc300)) return 1;
    }
    desc.width=10;
    if (!TEXTURE(desc,0,other) || other) return 2;
    desc.width=8; desc.bind=0x28;
    if (!TEXTURE(desc,0,other) || other) return 3;
    desc.bind=0x88;
    if (!TEXTURE(desc,0,other) || other) return 3;
    desc.bind=8;
    for (u32 level=0;level<4;++level) {
        u32 count=level ? 1 : 2;
        mip_data[level].data=source[level];
        mip_data[level].pitch=count*bytes+3;
        for (u32 y=0;y<count;++y) for (u32 x=0;x<count;++x)
            encode(source[level]+y*mip_data[level].pitch+x*bytes,fmt,level?3+level:x+2*y);
    }
    encode(patch,fmt,5);
    mip_data[3].pitch=bytes-1;
    if (!TEXTURE(desc,mip_data,other) || other) return 4;
    mip_data[3].pitch=bytes;
    if (TEXTURE(desc,mip_data,image) || TEXTURE(staging,0,read)) return 5;
    if (test==8) {
        srv bad={parent,4,0,4};
        if (!SRV(image,0,other) || other || !SRV(image,&bad,other) || other) return 5;
    }
    if (test==1) UPDATE(&bad_rect,bytes);
    if (test==2) UPDATE(&bottom_right,bytes-1);
    if (test==3) REGION(2,0,&bottom_right);
    if (test==4) REGION(0,0,&bad_rect);
    if (test==5) UPDATE(&partial,2*bytes);
    if (test==6) REGION(0,0,&partial);
    UPDATE(&bottom_right,bytes);
    SLOT(copy,context,47)(context,read,image);
    for (u32 level=0;level<4;++level) {
        if (!raw(read,level,bytes,0)) return 6+level;
        if (!sample_image(image,fmt,level)) return 10+level;
    }
    REGION(0,0,&bottom_right);
    if (!raw(read,0,bytes,1) || DROP(read) || DROP(image)) return 14;
    return 0;
}

int entry(u32 test) {
    if (D3D11CreateDevice(0,1,0,0,0,0,7,&device,0,&context)) return 1;
    if (BUFFER(vdesc,vd,vb) || BUFFER(i16,data16,ib) || SAMPLER(&nearest,point) ||
        SLOT(shader,device,12)(device,&vertex.magic,vertex.size,0,&vs) ||
        SLOT(make_layout,device,11)(device,layout,2,&vertex.magic,vertex.size,&inputs) ||
        SLOT(shader,device,15)(device,&pixel.magic,pixel.size,0,&ps)) return 2;
    if (TEXTURE(target_desc,0,rt) || TEXTURE(read_desc,0,back) ||
        SLOT(make,device,9)(device,rt,0,&rtv)) return 3;
    u32 stride=32,offset=0;
    SLOT(ia,context,17)(context,inputs);
    SLOT(vertex_buffer,context,18)(context,0,1,&vb,&stride,&offset);
    SLOT(index_buffer,context,19)(context,ib,57,2);
    SLOT(topology,context,24)(context,4);
    SLOT(bind,context,11)(context,vs,0,0);
    SLOT(bind,context,9)(context,ps,0,0);
    SLOT(set,context,10)(context,1,1,&point);
    SLOT(set_viewport,context,44)(context,1,&port);
    SLOT(target,context,33)(context,1,&rtv,0);
    wide_bc3=test==7;
    for (u32 i=0;i<sizeof(formats)/sizeof(*formats);++i) {
        if (wide_bc3 && formats[i]!=77) continue;
        int failure=exercise(formats[i],parents[i],test);
        if (failure) return 10+15*i+failure;
    }
    SLOT(reset,context,110)(context);
    if (DROP(vb) || DROP(ib) || DROP(inputs) || DROP(vs) || DROP(ps) || DROP(point) ||
        DROP(rtv) || DROP(rt) || DROP(back) || DROP(context) || DROP(device)) return 195;
    if (wide_bc3) return PRINT("BC3 wide ramp verified 256 samples and 176 source bytes\n") ? 0 : 196;
    if (test==8) return PRINT("DXBC typeless blocks verified 3072 pixels and 1760 source bytes\n") ? 0 : 196;
    return PRINT("DXBC block compression verified 3072 pixels and 1760 source bytes\n") ? 0 : 196;
}
