#pragma once

// SDK-free Shader Model 5 compute containers and D3D11 method signatures.
#include "quad.h"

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
#define END 0x0100003e
#define CS(code,out) SLOT(shader,device,18)(device,&code.magic,code.size,0,&out)
#define UAV(image,desc,out) SLOT(make,device,8)(device,image,desc,&out)
#define SET_CS(sh) SLOT(compute_shader,context,69)(context,sh,0,0)
#define DISPATCH(x,y,z) SLOT(dispatch,context,41)(context,x,y,z)
#define INDIRECT(buffer,offset) SLOT(indirect,context,42)(context,buffer,offset)
#define COPY(dst,src) SLOT(copy,context,47)(context,dst,src)
