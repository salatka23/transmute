// SDK-free D3D11. Compare raw texel storage and shader conversions separately.
// Point samples use the existing indexed quad's exact projected coordinates.
#include "quad.h"
int _fltused;

typedef u32 (*check_format)(object*,u32,u32*);
typedef struct { u32 x,y,z,r,b,end; } box;
typedef void (*update)(object*,object*,u32,const box*,const void*,u32,u32);
typedef struct {
    u32 id,bytes;
    u32 initial[4],white[4];
    u32 decoded,bright;
} encoding;
#define F25 0x3e800000
#define F50 0x3f000000
#define F75 0x3f400000
#define F1 0x3f800000
#define R 0xff0000ff
#define RG 0xff00ffff
#define WHITE 0xffffffff
static const encoding formats[]={
    {61,1,{0x40},{0xff},0xff000040,R},       // R8_UNORM
    {49,2,{0x8040},{0xffff},0xff008040,RG},  // RG8_UNORM
    {28,4,{0x408040c0},{WHITE},0x408040c0,WHITE},
    {87,4,{0x408040c0},{WHITE},0x40c04080,WHITE},
    // IEC 61966-2-1: encoded bytes 192,64,128 decode to 134,13,55.
    // The alpha channel remains linear.
    {29,4,{0x408040c0},{WHITE},0x40370d86,WHITE},
    {91,4,{0x408040c0},{WHITE},0x40860d37,WHITE},
    {54,2,{0x3400},{0x3c00},0xff000040,R},  // binary16 (1/4,1/2,3/4,1/2)
    {34,4,{0x38003400},{0x3c003c00},0xff008040,RG},
    {10,8,{0x38003400,0x38003a00},{0x3c003c00,0x3c003c00},0x80bf8040,WHITE},
    {41,4,{F25},{F1},0xff000040,R},
    {16,8,{F25,F50},{F1,F1},0xff008040,RG},
    {2,16,{F25,F50,F75,F50},{F1,F1,F1,F1},0x80bf8040,WHITE},
    {56,2,{0x4040},{0xffff},0xff000040,R},  // UNORM16, values replicated from UNORM8
    {35,4,{0x80804040},{WHITE},0xff008040,RG},
    {11,8,{0x80804040,0x8080bfbf},{WHITE,WHITE},0x80bf8040,WHITE},
    {24,4,{257u|(513u<<10)|(767u<<20)|(2u<<30)},{WHITE},0xaabf8040,WHITE}
};
// DXGI typeless parent for each of the independently encoded test
// vectors. Binary16 and UNORM16 views share the same family per width.
static const u32 storage[]={60,48,27,90,27,90,53,33,9,39,15,1,53,33,9,23};
_Static_assert(sizeof(storage)/sizeof(*storage)==sizeof(formats)/sizeof(*formats),"parent count");
static const sampler nearest={0,3,3,3,0,1,1,{0},0,16};
static const viewport port={0,0,5,3,0,1};
static const box patch={2,1,0,5,3,1};
static const texture target_desc={5,3,1,1,28,1,0,0,0x20};
static const texture stage_desc={5,3,1,1,28,1,0,3,0,0x20000};
static object *device,*context,*vb,*ib,*vs,*ps,*inputs,*point,*result,*rtv,*stage,*other;
static u8 padded[3*83];
#define DRAW() SLOT(indexed,context,12)(context,6,1,1)
#define BIND(view) SLOT(set,context,8)(context,2,1,&view)
#define OUTPUT_TO(view) SLOT(target,context,33)(context,1,&view,0)
#define MAP(obj,mode,out) SLOT(map_fn,context,14)(context,obj,0,mode,0,&out)
#define UNMAP(obj) SLOT(unmap,context,15)(context,obj,0)
#define COPY(dst,src) SLOT(copy,context,47)(context,dst,src)
#define UPDATE(dst,rect,ptr,pitch) SLOT(update,context,48)(context,dst,0,rect,ptr,pitch,0)

static int white(u32 x,u32 y,u32 pass) {
    return (((x+2*y)%3)==1) ^ (pass==1 || (pass==2 && x>=2 && y>=1));
}

static int raw(const encoding* e,u32 pass,u8* base,u32 pitch,int write) {
    for (u32 y=0;y<3;++y) for (u32 x=0;x<5;++x) {
        const u8* expected=(const u8*)(white(x,y,pass) ? e->white : e->initial);
        u8* dst=base+pitch*y+x*e->bytes;
        for (u32 b=0;b<e->bytes;++b) {
            if (write) dst[b]=expected[b];
            else if (dst[b]!=expected[b]) return 0;
        }
    }
    return 1;
}

static int read_raw(const encoding* e,u32 pass,object* image,object* staging) {
    mapping m;
    COPY(staging,image);
    if (MAP(staging,1,m) || !m.data || m.row<5*e->bytes || !raw(e,pass,m.data,m.row,0)) return 0;
    UNMAP(staging);
    return 1;
}

static int sample(const encoding* e,u32 pass) {
    mapping m;
    DRAW();
    COPY(stage,result);
    if (MAP(stage,1,m) || !m.data || m.row<20) return 0;
    for (u32 y=0;y<3;++y) for (u32 x=0;x<5;++x) {
        const u32* row=(const u32*)((u8*)m.data+y*m.row);
        // floor((2*(x+1/2)/5 - 1/2)*5), clamped to [0,4], likewise for y.
        u32 u=x<2 ? 0 : x==2 ? 2 : 4;
        if (row[x]!=(white(u,y,pass)?e->bright:e->decoded)) return 0;
    }
    UNMAP(stage);
    return 1;
}

static int exercise(const encoding* e,u32 test) {
    texture dyn={5,3,1,1,e->id,1,0,2,8,0x10000};
    texture staging_desc={5,3,1,1,e->id,1,0,3,0,0x20000};
    texture plain={5,3,1,1,e->id,1,0,0,8};
    texture observed;
    u32 flags=0;
    object *image,*view,*staging,*dst,*none=0;
    mapping m,duplicate;
    const u32 pitch=5*e->bytes+3;
    initial init={padded,pitch};
    raw(e,0,padded,pitch,1);
    if (SLOT(check_format,device,29)(device,e->id,&flags) || (flags&0x24220)!=0x24220) return 1;
    srv typed={e->id,4,0,1};
    if (test==3) {
        dyn.format=plain.format=storage[e-formats];
        if (SLOT(check_format,device,29)(device,dyn.format,&flags) ||
            (flags&0x100020)!=0x100020 || (flags&0xc300)) return 1;
    }
    if (TEXTURE(dyn,&init,image) || TEXTURE(staging_desc,0,staging) ||
        SRV(image,test==3 ? &typed : 0,view)) return 2;
    SLOT(describe,image,10)(image,&observed);
    if (observed.format!=dyn.format || observed.cpu!=0x10000 || observed.usage!=2) return 3;
    if (test==3) {
        srv bad={dyn.format,4,0,1},actual;
        if (!SRV(image,0,other) || other || !SRV(image,&bad,other) || other) return 3;
        SLOT(describe,view,8)(view,&actual);
        if (actual.format!=e->id || actual.dimension!=4 || actual.levels!=1) return 3;
    }
    init.pitch=5*e->bytes-1;
    if (!TEXTURE(dyn,&init,other) || other || !MAP(image,1,m) || !MAP(image,5,m) ||
        !SLOT(map_fn,context,14)(context,image,0,4,0x100000,&m) ||
        !SLOT(map_fn,context,14)(context,image,1,4,0,&m)) return 4;
    init.pitch=pitch;
    BIND(view);
    if (test==1) {
        if (MAP(image,4,m)) return 5;
        DRAW(); // A mapped resource cannot be sampled.
        return 6;
    }
    if (test==2) {
        UPDATE(image,0,padded,pitch); // Dynamic resources require Map/Unmap.
        return 7;
    }
    if (!read_raw(e,0,image,staging) || !sample(e,0)) return 8;
    if (MAP(image,4,m) || !m.data || m.row<5*e->bytes || !MAP(image,4,duplicate)) return 9;
    raw(e,1,m.data,m.row,1);
    UNMAP(image);
    // The SRV stayed bound over WRITE_DISCARD. Observe replacement bytes.
    if (!read_raw(e,1,image,staging) || !sample(e,1)) return 10;
    BIND(none);
    if (DROP(view) || DROP(image) || TEXTURE(plain,&init,dst)) return 11;
    raw(e,2,padded,pitch,1);
    UPDATE(dst,&patch,padded+pitch+2*e->bytes,pitch);
    if (!read_raw(e,2,dst,staging) || DROP(dst) || DROP(staging)) return 12;
    return 0;
}

// Linear binary16 source sampled into an sRGB or half-float render target.
// For sRGB, round(255*(1.055*x^(1/2.4)-0.055)) over [.25,.5,.75].
// Alpha stays at .5. The half-float target must preserve the input bits.
static int encode(u32 format,u32 expected) {
    const texture src={1,1,1,1,10,1,0,1,8};
    texture dest=target_desc,read=stage_desc;
    dest.format=read.format=format;
    const initial init={formats[8].initial,8};
    object *source,*view,*image,*output,*back,*none=0;
    mapping m;
    if (TEXTURE(src,&init,source) || SRV(source,0,view) || TEXTURE(dest,0,image) ||
        SLOT(make,device,9)(device,image,0,&output) || TEXTURE(read,0,back)) return 0;
    OUTPUT_TO(output);
    BIND(view);
    DRAW();
    COPY(back,image);
    if (MAP(back,1,m) || !m.data || m.row<(format==10?40u:20u)) return 0;
    for (u32 y=0;y<3;++y) for (u32 x=0;x<5;++x) {
        const u32* row=(const u32*)((u8*)m.data+y*m.row);
        if (format==10) {
            if (row[2*x]!=0x38003400 || row[2*x+1]!=0x38003a00) return 0;
        } else if (row[x]!=expected) return 0;
    }
    UNMAP(back);
    BIND(none);
    OUTPUT_TO(none);
    return !DROP(view) && !DROP(source) && !DROP(output) && !DROP(image) && !DROP(back);
}

int entry(u32 test) {
    if (D3D11CreateDevice(0,1,0,0,0,0,7,&device,0,&context)) return 1;
    if (BUFFER(vdesc,vdata,vb) || BUFFER(i16,data16,ib) || SAMPLER(&nearest,point) ||
        SLOT(shader,device,12)(device,&vertex.magic,vertex.size,0,&vs) ||
        SLOT(make_layout,device,11)(device,layout,2,&vertex.magic,vertex.size,&inputs) ||
        SLOT(shader,device,15)(device,&pixel.magic,pixel.size,0,&ps)) return 2;
    if (TEXTURE(target_desc,0,result) || TEXTURE(stage_desc,0,stage) ||
        SLOT(make,device,9)(device,result,0,&rtv)) return 3;
    texture invalid={5,3,1,1,28,1,0,2,8,0};
    if (!TEXTURE(invalid,0,other) || other) return 4;
    invalid.cpu=0x10000; invalid.bind=0x28;
    if (!TEXTURE(invalid,0,other) || other) return 5;
    invalid.bind=8; invalid.cpu=0x30000;
    if (!TEXTURE(invalid,0,other) || other) return 6;
    invalid.cpu=0x10000; invalid.layers=2;
    if (!TEXTURE(invalid,0,other) || other) return 7;
    u32 stride=32,offset=0;
    SLOT(ia,context,17)(context,inputs);
    SLOT(vertex_buffer,context,18)(context,0,1,&vb,&stride,&offset);
    SLOT(index_buffer,context,19)(context,ib,57,2);
    SLOT(topology,context,24)(context,4);
    SLOT(bind,context,11)(context,vs,0,0);
    SLOT(bind,context,9)(context,ps,0,0);
    SLOT(set,context,10)(context,1,1,&point);
    SLOT(set_viewport,context,44)(context,1,&port);
    OUTPUT_TO(rtv);
    for (u32 i=0;i<sizeof(formats)/sizeof(*formats);++i) {
        int failure=exercise(formats+i,test);
        if (failure) return 10+13*i+failure;
    }
    if (!encode(29,0x80e1bc89)) return 220;
    if (!encode(91,0x8089bce1)) return 221;
    if (!encode(10,0)) return 222;
    SLOT(reset,context,110)(context);
    if (DROP(vb) || DROP(ib) || DROP(inputs) || DROP(vs) || DROP(ps) || DROP(point) ||
        DROP(rtv) || DROP(result) || DROP(stage) || DROP(context) || DROP(device)) return 223;
    if (test==3) return PRINT("D3D11 typeless textures verified 16 encodings and 1245 texels\n") ? 0 : 224;
    return PRINT("D3D11 texture formats verified 16 encodings and 1245 texels\n") ? 0 : 224;
}
