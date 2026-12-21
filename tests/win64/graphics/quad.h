#pragma once

// Shared owned SM4 shaders and indexed quad used by the guest graphics tests.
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
    u32 shdr,slen,words[48];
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

// A draw or dispatch cannot consume a buffer while it is mapped. Use
// this genuinely invalid state for stage-specific failure checks.
// D3D11 §7.5 defines missing and short CB reads as zero-filled.
static inline int mapped_constants_for_draw(object* device,object* context,u32 api,u32 slot) {
    const buffer desc={16,2,4,0x10000};
    object* value;
    mapping m;
    if (SLOT(make,device,3)(device,&desc,0,&value) ||
        SLOT(map_fn,context,14)(context,value,0,4,0,&m) || !m.data) return 0;
    SLOT(set,context,api)(context,slot,1,&value);
    return DROP(value)==1;
}

// NULL samplers and textures are valid (see sample_defaults.py). To
// exercise actual invalid draws, leave a dynamic texture mapped or bind
// a 2D array to a shader declaring an ordinary two-dimensional resource.
static inline int invalid_sample_texture(object* device,object* context,u32 api,u32 slot,int mapped) {
    const texture desc=mapped ? (texture){2,2,1,1,28,1,0,2,8,0x10000} :
                                (texture){2,2,1,2,28,1,0,0,8};
    object *image,*view;
    mapping m;
    if (TEXTURE(desc,0,image) || SRV(image,0,view) ||
        (mapped && SLOT(map_fn,context,14)(context,image,0,4,0,&m))) return 0;
    SLOT(set,context,api)(context,slot,1,&view);
    return DROP(view)==1 && DROP(image)==1;
}
