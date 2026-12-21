// D3D11 R32_TYPELESS family copies are bit preserving. Odd dimensions,
// padded rows and a nonzero source/destination subresource exercise
// guest subresource ordering and alignment independently.
#include "quad.h"
int _fltused;

typedef void (*clear_z)(object*,object*,u32,float,u8);
typedef void (*update)(object*,object*,u32,const void*,const void*,u32,u32);
typedef void (*region)(object*,object*,u32,u32,u32,u32,object*,u32,const void*);
#define COPY(dst,src) SLOT(copy,context,47)(context,dst,src)
#define REGION(dst,to,src,from,box) SLOT(region,context,46)(context,dst,to,0,0,0,src,from,box)
#define WIDTH 65
#define HEIGHT 129
static const texture target_desc={WIDTH,HEIGHT,1,1,39,1,0,0,0x48};
static const texture depth={WIDTH,HEIGHT,1,1,40,1,0,0,0x40};
static const texture stage={WIDTH,HEIGHT,1,1,41,1,0,3,0,0x20000};
static const texture aliased={WIDTH,HEIGHT,1,1,39,1,0,0,0x28};
static const texture raw_stage={WIDTH,HEIGHT,1,1,39,1,0,3,0,0x20000};
static const texture source={2*WIDTH,2*HEIGHT,2,2,41,1,0,0,8};
static const texture array_stage={2*WIDTH,2*HEIGHT,2,2,39,1,0,3,0,0x20000};
static const u32 dsv_desc[]={40,3,0,0,0,0};
static const u32 whole[]={0,0,0,WIDTH,HEIGHT,1};
static const srv red={41,4,0,1},bad={40,4,0,1};
static const float fill[]={.8125f,1,0,1};
static object *device,*context,*z,*typed,*view,*read,*table,*back,*plain,*typed_view,*as_input,*aux,*other;
static u32 rows[HEIGHT][WIDTH+3];

static u32 value(u32 x,u32 y) {
    return 0x3e000001+(y<<9)+3*x; // finite, in [0,1], low mantissa bits vary
}

static int verify(object* data,u32 sub,u32 fixed) {
    mapping m;
    if (SLOT(map_fn,context,14)(context,data,sub,1,0,&m) || !m.data || m.row<4*WIDTH) return 0;
    for (u32 y=0;y<HEIGHT;++y) {
        const u32* row=(const u32*)((u8*)m.data+y*m.row);
        for (u32 x=0;x<WIDTH;++x) if (row[x]!=(fixed ? fixed : value(x,y))) return 0;
    }
    SLOT(unmap,context,15)(context,data,sub);
    return 1;
}

int entry(u32 test) {
    if (D3D11CreateDevice(0,1,0,0,0,0,7,&device,0,&context)) return 1;
    if (TEXTURE(target_desc,0,z) || TEXTURE(depth,0,typed) ||
        TEXTURE(stage,0,read) || TEXTURE(source,0,table) ||
        SLOT(make,device,10)(device,z,dsv_desc,&view)) return 2;
    if (test) {
        // Even a full-size explicit box is forbidden for depth copies.
        if (test==1) REGION(read,0,z,0,whole);
        if (test==2) REGION(typed,0,table,3,whole);
        return 3;
    }
    SLOT(clear_z,context,53)(context,view,1,.375f,0);
    COPY(read,z);
    if (!verify(read,0,0x3ec00000)) return 4;
    if (TEXTURE(aliased,0,plain) || TEXTURE(raw_stage,0,aux) ||
        TEXTURE(array_stage,0,back)) return 5;
    if (!SLOT(make,device,9)(device,plain,0,&other) || other ||
        !SLOT(make,device,9)(device,plain,&bad,&other) || other ||
        !SLOT(make,device,10)(device,plain,dsv_desc,&other) || other ||
        SLOT(make,device,9)(device,plain,&red,&typed_view) || SRV(plain,&red,as_input)) return 6;
    for (u32 y=0;y<HEIGHT;++y) for (u32 x=0;x<WIDTH+3;++x)
        rows[y][x]=x<WIDTH ? value(x,y) : 0xdeadbeef;
    SLOT(update,context,48)(context,table,3,0,rows,sizeof(rows[0]),0);
    REGION(typed,0,table,3,0);
    REGION(back,3,typed,0,0);
    if (!verify(back,3,0)) return 7;
    COPY(z,typed);
    COPY(aux,z);
    if (!verify(aux,0,0)) return 8;
    SLOT(clear,context,50)(context,typed_view,fill);
    COPY(typed,plain);
    COPY(aux,typed);
    if (!verify(aux,0,0x3f500000)) return 9;
    REGION(z,0,table,3,0);
    COPY(plain,z);
    COPY(read,plain);
    if (!verify(read,0,0)) return 10;
    if (DROP(typed_view) || DROP(as_input) || DROP(plain) || DROP(table) || DROP(read) ||
        DROP(back) || DROP(aux) || DROP(typed) || DROP(view) || DROP(z) ||
        DROP(context) || DROP(device)) return 11;
    return PRINT("DXGI depth copies verified 41925 DWORDs\n") ? 0 : 12;
}
