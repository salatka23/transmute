// SM5 ld_uav_typed and store_uav_typed. For every lane, return all
// components of a read/write u3 and a read-only t63, then XOR their
// storage bits back into u3. The two views cover different mip levels.
#include "compute.h"
int _fltused;

typedef struct { u32 format,dimension,first,count,flags; } raw_view;
#define RESOURCE 0x04001858
#define OUTPUT_VIEW 0x0400189c
#define LOAD 0x060000a3
#define STORE 0x060000a4
static compute transform=CODE(
    GROUP(4,4,1),INPUT,
    RESOURCE,0x107000,63,0x5555,OUTPUT_VIEW,0x11e000,3,0x5555,
    0x0300009d,0x11e000,7,0x02000068,4,
    0x04000036,0x100032,0,0x20e46,
    0x05000036,0x1000c2,0,0x4001,0,
    0x0700002d,0x1000f2,1,0x100e46,0,0x107e46,63,
    LOAD,0x1000f2,2,0x20e46,0x11ee46,3,
    // Address 32 * (16 * DispatchThreadID.y + DispatchThreadID.x).
    0x06000029,0x100012,3,0x2001a,0x4001,4,
    0x0600001e,0x100012,3,0x10000a,3,0x2000a,
    0x07000029,0x100012,3,0x10000a,3,0x4001,5,
    0x070000a6,0x11e0f2,7,0x10000a,3,0x100e46,1,
    0x0700001e,0x100012,3,0x10000a,3,0x4001,16,
    0x070000a6,0x11e0f2,7,0x10000a,3,0x100e46,2,
    0x07000057,0x100012,2,0x10000a,2,0x10000a,1,
    STORE,0x11e0f2,3,0x20e46,0x100e46,2,END
);
// Read-only UAV access must also honor the resource swizzle before
// applying the destination mask. Preserve both middle DWORDs.
static compute inspect=CODE(
    GROUP(12,1,1),INPUT,OUTPUT_VIEW,0x11e000,3,0x5555,
    0x0300009d,0x11e000,7,0x02000068,2,
    0x05000036,0x1000f2,0,0x4001,0xf3b5ac19,
    LOAD,0x100092,0,0x20e46,0x11e1b6,3,
    0x06000029,0x100012,1,0x2000a,0x4001,4,
    0x070000a6,0x11e0f2,7,0x10000a,1,0x100e46,0,END
);
static object *device,*context,*other;
static u32 pixels[3][14][21],scratch[8][16][8];
#define GUARD 0xf3b5ac19u
static u32 pattern(u32 format,u32 level,u32 x,u32 y) {
    u32 start=format==41 ? 0x3e000001 : format==42 ? 0xff012347 : 0x80000003;
    return start+(level<<26)+y*307+x*7;
}

static int reject(u32 op,u32 offset,u32 value) {
    for (u32 slot=2;slot<transform.words[1];slot+=transform.words[slot]>>24) {
        if (transform.words[slot]!=op) continue;
        u32 saved=transform.words[slot+offset];
        transform.words[slot+offset]=value;
        u32 hr=CS(transform,other);
        transform.words[slot+offset]=saved;
        return hr!=0 && !other;
    }
    return 0;
}
static int verify(u32 format,u32 unbound,object* log,object* staged) {
    mapping map;
    if (SLOT(map_fn,context,14)(context,log,0,1,0,&map) || !map.data || map.row<sizeof(scratch)) return 18;
    const u32* row=map.data;
    const u32 one=format==41 ? 0x3f800000 : 1;
    for (u32 y=0;y<8;++y) for (u32 x=0;x<16;++x,row+=8) {
        if (x>=12) {
            for (u32 k=0;k<8;++k) if (row[k]!=GUARD) return 19;
            continue;
        }
        // Per the ld contract, an out-of-bounds R32 access still has
        // implicit alpha 1. An unbound SRV instead returns all zeros.
        u32 expected=unbound ? 0 : pattern(format,0,x,y);
        if (row[0]!=expected || row[1] || row[2] || row[3]!=(unbound ? 0 : one)) return 20;
        expected=(x<9 && y<7) ? pattern(format,1,x,y) : 0;
        if (row[4]!=expected || row[5] || row[6] || row[7]!=one) return 21;
    }
    SLOT(unmap,context,15)(context,log,0);
    for (u32 level=0;level<3;++level) {
        u32 width=18>>level,height=14>>level;
        if (SLOT(map_fn,context,14)(context,staged,level,1,0,&map) || !map.data || map.row<4*width) return 22;
        for (u32 y=0;y<height;++y) for (u32 x=0;x<width;++x) {
            row=(const u32*)((u8*)map.data+y*map.row);
            u32 expected=pattern(format,level,x,y);
            if (level==1 && !unbound) expected^=pattern(format,0,x,y);
            if (row[x]!=expected) return 23;
        }
        SLOT(unmap,context,15)(context,staged,level);
    }
    return 0;
}

static int run(u32 format,u32 direct,u32 test) {
    const u32 type=format==41 ? 0x5555 : format==42 ? 0x4444 : 0x3333;
    transform.words[11]=test==2 ? 0x3333 : type;
    transform.words[15]=test==1 ? 0x4444 : type;
    object *cs,*data,*u,*t,*copy_to,*storage,*raw,*log;
    if (CS(transform,cs)) return 2;
    u32 flags=0,pair[]={format,~0u};
    if (SLOT(check_format,device,29)(device,format,&flags) || (flags&0x2000100)!=0x2000100 ||
        SLOT(check_feature,device,33)(device,3,pair,8) || (pair[1]&0xc0)!=0xc0) return 3;
    const texture image={18,14,3,1,direct ? format : 39,1,0,0,0x88};
    const texture staging={18,14,3,1,format,1,0,3,0,0x20000};
    const initial upload[]={{pixels[0],84},{pixels[1],84},{pixels[2],84}};
    const srv level0={format,4,0,1};
    const uav_desc level1={format,4,1},invalid={40,4,1};
    for (u32 level=0;level<3;++level)
        for (u32 y=0;y<14;++y) for (u32 x=0;x<21;++x) pixels[level][y][x]=pattern(format,level,x,y);
    if (TEXTURE(image,upload,data) || TEXTURE(staging,0,copy_to) ||
        SRV(data,&level0,t) || UAV(data,&level1,u)) return 4;
    if (!UAV(data,&invalid,other) || other || (!direct && (!UAV(data,0,other) || other))) return 5;
    const buffer output={sizeof(scratch),0,0x80,0,0x20},read={sizeof(scratch),3,0,0x20000};
    const initial seed={scratch};
    const raw_view desc={39,1,0,sizeof(scratch)/4,1};
    for (u32 y=0;y<8;++y) for (u32 x=0;x<16;++x)
        for (u32 k=0;k<8;++k) scratch[y][x][k]=GUARD;
    if (BUFFER(output,seed,storage) || SLOT(make,device,3)(device,&read,0,&log) ||
        UAV(storage,&desc,raw)) return 6;
    if (!direct) SLOT(set,context,67)(context,63,1,&t);
    SLOT(uav_set,context,68)(context,3,1,&u,0);
    SLOT(uav_set,context,68)(context,7,1,&raw,0);
    SLOT(set,context,105)(context,63,1,&other);
    if (other!=(direct ? 0 : t) || (other && !DROP(other))) return 7;
    SET_CS(cs);
    DISPATCH(3,2,1);
    COPY(log,storage);
    COPY(copy_to,data);
    int status=verify(format,direct,log,copy_to);
    if (status) return status;
    object *reader;
    inspect.words[11]=type;
    if (CS(inspect,reader)) return 24;
    SET_CS(reader);
    DISPATCH(1,1,1);
    COPY(log,storage);
    mapping map;
    if (SLOT(map_fn,context,14)(context,log,0,1,0,&map) || !map.data || map.row<192) return 25;
    const u32* row=map.data;
    for (u32 x=0;x<12;++x,row+=4) {
        u32 expected=x<9 ? pattern(format,1,x,0) : 0;
        if (x<9 && !direct) expected^=pattern(format,0,x,0);
        if (row[0]!=(format==41 ? 0x3f800000 : 1) ||
            row[1]!=GUARD || row[2]!=GUARD || row[3]!=expected) return 26;
    }
    SLOT(unmap,context,15)(context,log,0);
    SLOT(reset,context,110)(context);
    return DROP(reader) || DROP(cs) || DROP(u) || DROP(t) || DROP(raw) || DROP(storage) || DROP(log) ||
           DROP(data) || DROP(copy_to) ? 8 : 0;
}

int entry(u32 test) {
    if (D3D11CreateDevice(0,1,0,0,0,0,7,&device,0,&context)) return 1;
    for (u32 fmt=41;fmt<=43;++fmt) for (u32 direct=0;direct<=1;++direct) {
        int result=run(fmt,direct,test);
        if (result) return result;
    }
    if (!reject(LOAD,5,7) || !reject(LOAD,4,0x107e46) || !reject(STORE,1,0x11e012) ||
        !reject(OUTPUT_VIEW,3,0x1111) || !reject(OUTPUT_VIEW,3,0x1234) ||
        !reject(RESOURCE,3,0x4343)) return 9;
    if (DROP(context) || DROP(device)) return 10;
    return PRINT("DXBC typed UAV verified 648 lanes\n") ? 0 : 11;
}
