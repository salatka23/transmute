// One typeless ID3D11Texture2D; linear and sRGB SRVs/RTVs simultaneously
// describe mip 1. Copies preserve bits while texture views transform RGB.
#include "quad.h"
int _fltused;

typedef void (*get_resource)(object*,object**);
typedef u32 (*check_format)(object*,u32,u32*);
typedef void (*copy_region)(object*,object*,u32,u32,u32,u32,object*,u32,const void*);
#define COPY(dst,src) SLOT(copy,context,47)(context,dst,src)
#define REGION(dst,src) SLOT(copy_region,context,46)(context,dst,0,0,0,0,src,1,0)
#define RTV(image,desc,out) SLOT(make,device,9)(device,image,desc,&out)
#define OUTPUT_TO(out) SLOT(target,context,33)(context,1,&out,0)
#define SAMPLE(in) SLOT(set,context,8)(context,2,1,&in)
#define GET(slot,out) SLOT(set,context,73)(context,slot,1,&out)
static const sampler nearest={0,3,3,3,0,1,1,{0},0,16};
static const viewport port={0,0,4,4,0,1};
static const texture target_desc={4,4,1,1,28,1,0,0,0x20};
static const texture stage_desc={4,4,1,1,28,1,0,3,0,0x20000};
static const float color[]={.25f,.5f,1,.5f};
static object *device,*context,*rt,*back,*rtv,*other,*none;

static int pixels(object* staging,u32 mip,u32 value) {
    mapping m;
    if (SLOT(map_fn,context,14)(context,staging,mip,1,0,&m) || !m.data || m.row<16) return 0;
    for (u32 y=0;y<4;++y) {
        const u32* row=(const u32*)((u8*)m.data+y*m.row);
        for (u32 x=0;x<4;++x) if (row[x]!=value) return 0;
    }
    SLOT(unmap,context,15)(context,staging,mip);
    return 1;
}

static int identity(object* view,object* image,u32 format) {
    u32 desc[6];
    object* parent;
    SLOT(describe,view,8)(view,desc);
    SLOT(get_resource,view,7)(view,&parent);
    return parent==image && DROP(parent) && desc[0]==format && desc[1]==4 && desc[2]==1;
}

static int aliases(u32 family,u32 linear,u32 gamma,u32 failure) {
    object *image,*typed,*copy_all,*copy_part,*output[2],*input[2];
    texture source={8,8,2,1,family,1,0,0,0x28};
    texture whole={8,8,2,1,gamma,1,0,3,0,0x20000};
    texture part={4,4,1,1,linear,1,0,3,0,0x20000};
    u32 flags=0;
    if (TEXTURE(source,0,image)) return 4;
    if (SLOT(check_format,device,29)(device,family,&flags) || (flags&0x100020)!=0x100020 ||
        (flags&0xc300)) return 5; // storage, not a fully typed sample/target
    texture actual;
    SLOT(describe,image,10)(image,&actual);
    if (actual.format!=family || actual.mips!=2 || actual.width!=8) return 6;
    if (failure) {
        REGION(back,image); // guest BGRA cannot alias RGBA
        return 7;
    }
    if (!SRV(image,0,other) || other || !RTV(image,0,other) || other) return 8;
    const u32 bad[]={0,family,linear==28 ? 87u : 28u,41};
    for (u32 i=0;i<4;++i) {
        srv bad_view={bad[i],4,1,1};
        if (!SRV(image,&bad_view,other) || other || !RTV(image,&bad_view,other) || other) return 9;
    }
    source.format=linear;
    srv alias={gamma,4,1,1};
    if (TEXTURE(source,0,typed) || !SRV(typed,&alias,other) || other ||
        !RTV(typed,&alias,other) || other || DROP(typed)) return 10;
    if (TEXTURE(whole,0,copy_all) || TEXTURE(part,0,copy_part)) return 11;
    for (u32 i=0;i<2;++i) {
        u32 format=i ? gamma : linear;
        srv desc={format,4,1,1};
        if (SLOT(make,device,7)(device,image,&desc,0)!=1 || SLOT(make,device,9)(device,image,&desc,0)!=1 ||
            SRV(image,&desc,input[i]) || RTV(image,&desc,output[i]) ||
            !identity(input[i],image,format) || !identity(output[i],image,format)) return 12;
    }
    // The four typed view references keep the shared storage alive.
    if (DROP(image)!=4) return 13;
    SLOT(get_resource,input[0],7)(input[0],&image);
    for (u32 write=0;write<2;++write) {
        SAMPLE(input[1-write]);
        OUTPUT_TO(output[write]);
        GET(2,other);
        if (other) return 14;
        SAMPLE(input[write]);
        GET(2,other);
        if (other) return 15;
        SLOT(clear,context,50)(context,output[write],color);
        OUTPUT_TO(rtv);
        // Linear round(255*[.25,.5,1,.5]) and the corresponding encoded
        // RGB values round(255*(1.055*x^(1/2.4)-.055)). Alpha is unchanged.
        u32 bytes=write ? 0x80ffbc89 : 0x80ff8040;
        u32 physical=linear==28 ? bytes : write ? 0x8089bcff : 0x804080ff;
        COPY(copy_all,image);
        if (!pixels(copy_all,1,physical)) return 16;
        REGION(copy_part,image);
        if (!pixels(copy_part,0,physical)) return 17;
        for (u32 read=0;read<2;++read) {
            // Inverse transfer on linear byte values 64 and 128 yields
            // 13 and 55. Reading encoded RGB through a linear view
            // leaves each encoded byte unchanged.
            u32 expected=read ? (write ? 0x80ff8040 : 0x80ff370d) : bytes;
            SAMPLE(input[read]);
            SLOT(indexed,context,12)(context,6,1,1);
            COPY(back,rt);
            if (!pixels(back,0,expected)) return 18;
        }
    }
    SAMPLE(none);
    if (DROP(copy_all) || DROP(copy_part) || DROP(image)!=4) return 19;
    for (u32 i=0;i<2;++i) if (DROP(input[i]) || DROP(output[i])) return 20;
    return 0;
}

int entry(u32 test) {
    object *vb,*ib,*vs,*ps,*inputs,*point;
    if (D3D11CreateDevice(0,1,0,0,0,0,7,&device,0,&context)) return 1;
    if (BUFFER(vdesc,vdata,vb) || BUFFER(i16,data16,ib) || SAMPLER(&nearest,point) ||
        SLOT(shader,device,12)(device,&vertex.magic,vertex.size,0,&vs) ||
        SLOT(make_layout,device,11)(device,layout,2,&vertex.magic,vertex.size,&inputs) ||
        SLOT(shader,device,15)(device,&pixel.magic,pixel.size,0,&ps)) return 2;
    if (TEXTURE(target_desc,0,rt) || TEXTURE(stage_desc,0,back) || RTV(rt,0,rtv)) return 3;
    u32 stride=32,offset=0;
    SLOT(ia,context,17)(context,inputs);
    SLOT(vertex_buffer,context,18)(context,0,1,&vb,&stride,&offset);
    SLOT(index_buffer,context,19)(context,ib,57,2);
    SLOT(topology,context,24)(context,4);
    SLOT(bind,context,11)(context,vs,0,0);
    SLOT(bind,context,9)(context,ps,0,0);
    SLOT(set,context,10)(context,1,1,&point);
    SLOT(set_viewport,context,44)(context,1,&port);
    int status=aliases(90,87,91,test);
    if (!status) status=aliases(27,28,29,0);
    if (status) return status;
    SLOT(reset,context,110)(context);
    if (DROP(vb) || DROP(ib) || DROP(inputs) || DROP(vs) || DROP(ps) || DROP(point) ||
        DROP(rtv) || DROP(rt) || DROP(back) || DROP(context) || DROP(device)) return 21;
    return PRINT("DXGI texture aliases verified 256 pixels\n") ? 0 : 22;
}
