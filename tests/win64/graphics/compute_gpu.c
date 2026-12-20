// Shader Model 5 typed UAV dispatch. Three different group layouts cover a
// non-multiple viewport. Compare all stores against CPU arithmetic below.
#include "quad.h"
int _fltused;

typedef void (*compute_shader)(object*,object*,object**,u32);
typedef void (*get_shader)(object*,object**,object**,u32*);
typedef void (*uav_set)(object*,u32,u32,object**,const u32*);
typedef void (*dispatch)(object*,u32,u32,u32);
typedef void (*indirect)(object*,object*,u32);
typedef void (*get_resource)(object*,object**);
typedef void (*update)(object*,object*,u32,void*,const void*,u32,u32);
typedef u32 (*check_format)(object*,u32,u32*);
typedef u32 (*check_feature)(object*,u32,void*,u32);
typedef struct { u32 format,dimension,mip,unused[2]; } uav_desc;
typedef struct {
    u32 magic,digest[4],version,size,parts,offset[4];
    u32 input[4],output[4],stat,stat_size,stats[37];
    u32 shex,slen,words[128];
} compute;
_Static_assert(__builtin_offsetof(compute,words)==244 && sizeof(uav_desc)==20,"SM5 wire layout");
#define WORDS(...) (2+sizeof((const u32[]){__VA_ARGS__})/sizeof(u32))
#define CODE(...) { \
    0x43425844,{0},1,244+4*WORDS(__VA_ARGS__),4,{48,64,80,236}, \
    {0x4e475349,8,0,8},{0x4e47534f,8,0,8},0x54415453,148,{0}, \
    0x58454853,4*WORDS(__VA_ARGS__),{0x50050,WORDS(__VA_ARGS__),__VA_ARGS__} \
}
#define GROUP(x,y,z) 0x0400009b,x,y,z
#define INPUT 0x0200005f,0x20072
#define CB 0x04000059,0x208e46,1,2
#define OUTPUT_UAV(type) 0x0400189c,0x11e000,3,type
#define STORE 0x060000a4,0x11e0f2,3,0x20e46,0x100e46,2
#define END 0x0100003e

// cs_5_0, u3 unorm4, t2 float4. GroupIndex = local.y*4 + local.x.
// Read .bgra, scale RGB by the first constant vector and write
// (GroupIndex+1)/16 into alpha. No sampler or graphics pipeline.
static compute transform=CODE(
    GROUP(4,3,1),CB,0x04001858,0x107000,2,0x5555,OUTPUT_UAV(0x1111),
    INPUT,0x0200005f,0x24001,0x02000068,3,
    0x04000036,0x100032,0,0x20e46,
    0x05000036,0x1000c2,0,0x4001,0,
    0x0700002d,0x1000f2,1,0x100e46,0,0x107c66,2,
    0x08000038,0x100072,2,0x100e46,1,0x208e46,1,0,
    0x04000056,0x100082,2,0x24001,
    0x0b000032,0x100082,2,0x10003a,2,0x20800a,1,1,0x20801a,1,1,
    STORE,END
);

// Indirect dispatch, (group.x,group.y,local.x,local.y) / 4.
static const compute tiles=CODE(
    GROUP(3,2,1),CB,OUTPUT_UAV(0x1111),INPUT,
    0x0200005f,0x21072,0x0200005f,0x22072,0x02000068,3,
    0x04000056,0x100032,2,0x21e46,
    0x04000056,0x1000c2,2,0x22446,
    0x08000038,0x1000f2,2,0x100e46,2,0x208e46,1,0,
    STORE,END
);

// R32_FLOAT output. Only X is stored in this format.
static const compute sequence=CODE(
    GROUP(8,4,1),OUTPUT_UAV(0x5555),INPUT,0x02000068,3,
    0x04000056,0x100032,2,0x20e46,
    0x09000032,0x1000f2,2,0x10001a,2,0x4001,0x41800000,0x10000a,2,
    STORE,END
);

#define CS(code,out) SLOT(shader,device,18)(device,&code.magic,code.size,0,&out)
#define UAV(image,desc,out) SLOT(make,device,8)(device,image,desc,&out)
#define SET_CS(sh) SLOT(compute_shader,context,69)(context,sh,0,0)
#define SET_UAV(view) SLOT(uav_set,context,68)(context,3,1,&view,&preserve)
#define GET_UAV() SLOT(set,context,106)(context,3,1,&other)
#define SET_SRV(view) SLOT(set,context,67)(context,2,1,&view)
#define DISPATCH(x,y,z) SLOT(dispatch,context,41)(context,x,y,z)
#define INDIRECT(buffer,offset) SLOT(indirect,context,42)(context,buffer,offset)
#define COPY(dst,src) SLOT(copy,context,47)(context,dst,src)
#define SET_CB() SLOT(set,context,71)(context,1,1,&cb)
#define GET_CB() SLOT(set,context,109)(context,1,1,&other)
#define UPDATE() SLOT(update,context,48)(context,cb,0,0,quadrants,0,0)

static const texture src={11,7,1,1,28,1,0,1,8},rgba={11,7,1,1,28,1,0,0,0x88};
static const texture result={11,7,1,1,41,1,0,0,0x80},readback={11,7,1,1,28,1,0,3,0,0x20000};
static const texture read_fp={11,7,1,1,41,1,0,3,0,0x20000};
static const texture srgb={11,7,1,1,29,1,0,0,0x80};
static u32 pixels[7][11],sentinel[7][11];
static const u32 preserve=~0u,dispatch_args[]={0xffffffff,4,4,1,0,7,1};
static const float factors[]={.5f,1,.25f,1,.0625f,.0625f,0,0};
static const float quadrants[]={.25f,.25f,.25f,.25f,0,0,0,0};
static const initial input={pixels,44},blank={sentinel,44},values={factors},params={dispatch_args};
static const buffer description={sizeof(factors),0,4},indirect_desc={sizeof(dispatch_args),0,0,0,0x10};
static object *device,*context,*first,*second,*third,*other,*none,*cb,*args;
static object *image,*dst,*fp,*stage,*stage_fp,*view,*alias,*out,*out_fp;
static u32 color(u32 x,u32 y) {
    return (16+4*x)|((27+8*x+y)<<8)|((80+12*y+2*x)<<16)|0xaa000000;
}
static u32 quarter(u32 value) { return (255*value+2)/4; }

static int verify(u32 pass) {
    mapping m;
    object *to=pass==3 ? stage_fp : stage;
    object *from=pass==3 ? fp : dst;
    COPY(to,from);
    if (SLOT(map_fn,context,14)(context,to,0,1,0,&m) || !m.data || m.row<44) return 0;
    for (u32 y=0;y<7;++y) for (u32 x=0;x<11;++x) {
        const u32* row=(const u32*)((u8*)m.data+y*m.row);
        if (pass==3) {
            if (((const float*)row)[x]!=(float)(16*y+x)) return 0;
            continue;
        }
        u32 expected=0x3c9b3689;
        if (pass==1) {
            u32 index=(y%3)*4+x%4;
            expected=(40+6*y+x)|((27+8*x+y)<<8)|((4+x)<<16)|(((255*(index+1)+8)/16)<<24);
        } else if (pass==2) {
            expected=quarter(x/3)|(quarter(y/2)<<8)|(quarter(x%3)<<16)|(quarter(y%2)<<24);
        }
        if (row[x]!=expected) return 0;
    }
    SLOT(unmap,context,15)(context,to,0);
    return 1;
}

static int lower_level(void) {
    // Binding a 10.x device must not imply Shader Model 5 capabilities.
    const u32 request=0xa100;
    u32 feature=0,support=0;
    object *limited=0;
    if (D3D11CreateDevice(0,1,0,0,&request,1,7,&limited,&feature,0) || feature!=request) return 0;
    if (SLOT(check_format,limited,29)(limited,28,&support) || (support&0x2000000) ||
        !SLOT(shader,limited,18)(limited,&transform.magic,transform.size,0,&other) || other ||
        !SLOT(make,limited,5)(limited,&rgba,0,&other) || other) return 0;
    return !DROP(limited);
}

static int swap_references(void) {
    // Borrow the context's two references, reverse the range and retain it
    // again. No object may be freed midway through the exchange.
    object *ab[2],*ba[2],*got[2],*nulls[2]={0};
    if (SRV(image,0,ab[0]) || SRV(dst,0,ab[1])) return 0;
    SLOT(set,context,67)(context,4,2,ab);
    ba[0]=ab[1]; ba[1]=ab[0];
    if (!DROP(ab[0]) || !DROP(ab[1])) return 0;
    SLOT(set,context,67)(context,4,2,ba);
    SLOT(set,context,105)(context,4,2,got);
    if (got[0]!=ba[0] || got[1]!=ba[1]) return 0;
    SLOT(set,context,67)(context,4,2,nulls);
    return !DROP(got[0]) && !DROP(got[1]);
}

int entry(u32 test) {
    if (D3D11CreateDevice(0,1,0,0,0,0,7,&device,0,&context)) return 1;
    if (!lower_level()) return 31;
    if (CS(transform,first) || CS(tiles,second) || CS(sequence,third)) return 2;
    transform.words[3]=0; // zero-sized threadgroup
    if (!CS(transform,other) || other) return 3;
    transform.words[3]=512; // exceeds 1024 total threads
    if (!CS(transform,other) || other) return 4;
    transform.words[3]=4; transform.words[5]=65;
    if (!CS(transform,other) || other) return 5;
    transform.words[5]=1; transform.words[16]=9; // UAV slot outside cs_5_0
    if (!CS(transform,other) || other) return 6;
    transform.words[16]=3; transform.offset[2]=64; // overlapping part
    if (!CS(transform,other) || other) return 7;
    transform.offset[2]=80;
    u32 flags=0,pair[]={28,~0u};
    if (SLOT(check_format,device,29)(device,28,&flags) || (flags&0x2000100)!=0x2000100 ||
        SLOT(check_feature,device,33)(device,3,pair,8) || pair[1]!=0x80 ||
        SLOT(check_format,device,29)(device,29,&flags) || (flags&0x2000000)) return 8;
    for (u32 y=0;y<7;++y) for (u32 x=0;x<11;++x) {
        pixels[y][x]=color(x,y);
        sentinel[y][x]=0x3c9b3689;
    }
    if (TEXTURE(src,&input,image) || TEXTURE(rgba,&blank,dst) || TEXTURE(result,&blank,fp) ||
        TEXTURE(readback,0,stage) || TEXTURE(read_fp,0,stage_fp) || SRV(image,0,view) ||
        SRV(dst,0,alias) || BUFFER(description,values,cb) || BUFFER(indirect_desc,params,args)) return 9;
    const uav_desc invalid={41,4,0},valid={28,4,0};
    if (!TEXTURE(srgb,0,other) || other || !UAV(image,0,other) || other ||
        !UAV(dst,&invalid,other) || other || UAV(dst,&valid,out) || UAV(fp,0,out_fp)) return 10;
    uav_desc observed;
    SLOT(describe,out,8)(out,&observed);
    if (observed.format!=28 || observed.dimension!=4 || observed.mip) return 11;
    SLOT(get_resource,out,7)(out,&other);
    if (other!=dst || !DROP(other)) return 12;
    if (!swap_references()) return 32;
    // UAV binding invalidates conflicting CS and PS SRVs. Attempting to
    // re-bind an overlapping SRV also leaves that slot null.
    SET_SRV(alias);
    SLOT(set,context,8)(context,2,1,&alias);
    SET_UAV(out);
    SLOT(set,context,105)(context,2,1,&other);
    if (other) return 13;
    SLOT(set,context,73)(context,2,1,&other);
    if (other) return 14;
    SET_SRV(alias);
    SLOT(set,context,105)(context,2,1,&other);
    if (other) return 15;
    SET_SRV(view);
    SET_CS(first);
    SET_CB();
    GET_CB();
    if (other!=cb || !DROP(other)) return 16;
    GET_UAV();
    if (other!=out || !DROP(other)) return 17;
    u32 classes=42;
    SLOT(get_shader,context,107)(context,&other,0,&classes);
    if (other!=first || classes || !DROP(other)) return 18;
    SLOT(set,context,105)(context,2,1,&other);
    if (other!=view || !DROP(other)) return 19;
    if (test) {
        if (test==1) SET_UAV(none);
        if (test==2) SLOT(set,context,71)(context,1,1,&none);
        if (test==3) SET_UAV(out_fp);
        if (test==4) DISPATCH(65536,1,1);
        if (test==5) INDIRECT(args,2);
        if (test==6) INDIRECT(cb,0);
        if (test==7) SET_CS(0);
        if (test==8) {
            object* outputs[]={out,out};
            SLOT(uav_set,context,68)(context,3,2,outputs,0);
        }
        if (test==9) INDIRECT(args,20);
        DISPATCH(3,3,1);
        return 20;
    }
    DISPATCH(0,3,1);
    INDIRECT(args,16);
    if (!verify(0)) return 21; // idle commands preserve the sentinel
    if (!DROP(first) || !DROP(view) || !DROP(image)) return 22;
    DISPATCH(3,3,1);
    if (!verify(1)) return 23;
    SET_CS(second);
    UPDATE();
    INDIRECT(args,4);
    if (!verify(2)) return 24;
    SET_CS(third);
    SET_UAV(out_fp);
    DISPATCH(2,2,1);
    if (!verify(3)) return 25;
    SLOT(reset,context,110)(context);
    GET_UAV();
    if (other) return 26;
    GET_CB();
    if (other) return 27;
    SLOT(get_shader,context,107)(context,&other,0,0);
    if (other) return 28;
    if (DROP(second) || DROP(third) || DROP(out) || DROP(out_fp) || DROP(alias) ||
        DROP(dst) || DROP(fp) || DROP(cb) || DROP(args) || DROP(stage) || DROP(stage_fp) ||
        DROP(context) || DROP(device)) return 29;
    return PRINT("DXBC SM5 dispatch verified 308 texels\n") ? 0 : 30;
}
