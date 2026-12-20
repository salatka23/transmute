// D3D11 Functional Specification §7.5: bounds are determined by the
// currently bound storage. Reads beyond it return zero in every lane.
#include "compute.h"
int _fltused;

typedef void (*instanced)(object*,u32,u32,u32,int,u32);
typedef struct {
    u32 magic,digest[4],version,size,parts,offset[3];
    u32 isgn,ilen; signature input;
    u32 osgn,olen; signature output;
    u32 shex,slen,words[80];
} shader5;
typedef struct { u32 format,dimension,first,count,flags; } raw_view;
#define BODY(stage,...) 0x58454853,4*WORDS(__VA_ARGS__),{stage,WORDS(__VA_ARGS__),__VA_ARGS__}
#define SET(api,x) SLOT(set,context,api)(context,13,1,&x)
#define SHADER(api,obj,result) SLOT(shader,device,api)(device,&obj.magic,obj.size,0,&result)
#define TARGET OUTPUT,{1,8,{{56,0,64,3,0,15}},"SV_Target"}

// Instance i reads scale and translation from cb13[2*i] and the color
// from cb13[2*i+1]. The latter uses immediate32 + relative addressing.
#define MESH \
    0x04000859,0x208e46,13,8, \
    0x0300005f,0x1010f2,0,0x04000060,0x101012,1,8, \
    0x04000067,0x1020f2,0,1,0x03000065,0x1020f2,1,0x02000068,2, \
    0x07000029,0x100012,0,0x10100a,1,0x4001,1, \
    0x07000036,0x1000f2,1,0x04208e46,13,0x10000a,0, \
    0x09000032,0x102032,0,0x101e46,0,0x100e46,1,0x1004e6,1, \
    0x05000036,0x1020c2,0,0x101e46,0, \
    0x08000036,0x1020f2,1,0x06208e46,13,1,0x10000a,0,END
static shader5 mesh={
    HEADER(WORDS(MESH)),{2,8,{{56,0,0,3,0,0xf0f},{72,0,8,1,1,0x101}},"POSITION","SV_InstanceID"},
    OUTPUT,{2,8,{{56,0,1,3,0,15},{72,0,0,3,1,15}},"SV_Position","TEXCOORD"},
    BODY(0x10050,MESH)
};
#define SHOW 0x03001062,0x1010f2,1,0x03000065,0x1020f2,0,0x05000036,0x1020f2,0,0x101e46,1,END
static const shader5 show={
    HEADER(WORDS(SHOW)),{1,8,{{56,0,0,3,1,0xf0f}},"TEXCOORD"},TARGET,BODY(0x50,SHOW)
};
#define LITERAL 0x04000059,0x208e46,13,2,0x03000065,0x1020f2,0,0x06000036,0x1020f2,0,0x208e46,13,1,END
static const shader5 literal={HEADER(WORDS(LITERAL)),{0,8},TARGET,BODY(0x50,LITERAL)};

// The first two lanes address negative indices, the final six read
// consecutive elements of a buffer declared with unknown length.
static const compute gather=CODE(
    GROUP(8,1,1),INPUT,0x0300009d,0x11e000,7,0x04000859,0x208e46,13,0,
    0x02000068,3,
    0x06000029,0x100012,0,0x2000a,0x4001,2,
    0x0600001e,0x100012,1,0x2000a,0x4001,0xfffffffe,
    0x07000036,0x100012,2,0x0420800a,13,0x10000a,1,
    0x070000a6,0x11e012,7,0x10000a,0,0x10000a,2,END
);
static const float table[][4]={
    {.5f,.5f,-.5f,.5f},{1,0,0,1},  {.5f,.5f,.5f,.5f},{0,1,0,1},
    {.5f,.5f,-.5f,-.5f},{0,0,1,1}, {.5f,.5f,.5f,-.5f},{1,1,0,1}
};
static const buffer full_desc={sizeof(table),1,4},partial_desc={48,1,4},tiny_desc={16,1,4};
static const buffer raw={32,0,0x80,0,0x20},read={32,3,0,0x20000};
static const raw_view uav={39,1,0,8,1};
static const initial values={table};
static const texture target_desc={16,16,1,1,28,1,0,0,0x20};
static const texture stage_desc={16,16,1,1,28,1,0,3,0,0x20000};
static const viewport port={0,0,16,16,0,1};
static const float magenta[]={1,0,1,1};
static object *device,*context,*full,*partial,*tiny,*none;
static object *vs,*ps,*unknown,*vb,*ib,*layout_obj,*rt,*back,*rtv,*other;

static u32 expected(u32 phase,u32 x,u32 y) {
    static const u32 quadrants[]={0xff0000ff,0xff00ff00,0xffff0000,0xff00ffff};
    u32 q=(x>=8)+2*(y>=8);
    if (phase==0) return quadrants[q];
    if (phase==1 && q<2) return q ? 0 : quadrants[0];
    if (phase<=2) return 0xffff00ff; // zero transform has zero area
    return phase==3 ? 0 : quadrants[0];
}

static int render(u32 phase) {
    SLOT(clear,context,50)(context,rtv,magenta);
    if (phase<=2) SLOT(instanced,context,20)(context,6,4,1,1,5);
    else SLOT(indexed,context,12)(context,6,1,1);
    COPY(back,rt);
    mapping m;
    if (SLOT(map_fn,context,14)(context,back,0,1,0,&m) || !m.data || m.row<64) return 0;
    for (u32 y=0;y<16;++y) {
        const u32* row=(const u32*)((u8*)m.data+y*m.row);
        for (u32 x=0;x<16;++x) if (row[x]!=expected(phase,x,y)) return 0;
    }
    SLOT(unmap,context,15)(context,back,0);
    return 1;
}

static int malformed(u32 index,u32 value) {
    u32 saved=mesh.words[index];
    mesh.words[index]=value;
    u32 hr=SHADER(12,mesh,other);
    mesh.words[index]=saved;
    return hr!=0 && !other;
}

static int raster(u32 test) {
    if (!test) {
        if (SHADER(12,mesh,vs) || SHADER(15,show,ps) ||
            SLOT(make_layout,device,11)(device,layout,1,&mesh.magic,mesh.size,&layout_obj)) return 3;
        // An immediate-only declaration, an oversized declaration,
        // nested relative indexing or an uninitialized index is invalid.
        if (!malformed(2,0x04000059) || !malformed(5,4097) ||
            !malformed(34,0x0420800a) || !malformed(34,0x10100a) || !malformed(35,1) ||
            !malformed(32,0x08208e46)) return 4;
        mesh.words[5]=0; // unknown size
        if (SHADER(12,mesh,unknown)) return 5;
    } else {
        if (SHADER(12,vertex,vs) || SHADER(15,literal,ps) ||
            SLOT(make_layout,device,11)(device,layout,2,&vertex.magic,vertex.size,&layout_obj)) return 6;
    }
    if (BUFFER(vdesc,vdata,vb) || BUFFER(i16,data16,ib) || TEXTURE(target_desc,0,rt) ||
        TEXTURE(stage_desc,0,back) || SLOT(make,device,9)(device,rt,0,&rtv)) return 7;
    u32 stride=32,offset=0;
    SLOT(ia,context,17)(context,layout_obj);
    SLOT(vertex_buffer,context,18)(context,0,1,&vb,&stride,&offset);
    SLOT(index_buffer,context,19)(context,ib,57,2);
    SLOT(topology,context,24)(context,4);
    SLOT(bind,context,11)(context,vs,0,0);
    SLOT(bind,context,9)(context,ps,0,0);
    SLOT(set_viewport,context,44)(context,1,&port);
    SLOT(target,context,33)(context,1,&rtv,0);
    if (!test) {
        SET(7,full);
        if (!render(0)) return 8;
        SET(7,partial);
        if (!render(1)) return 9;
        SET(7,none);
        if (!render(2)) return 10;
        SLOT(bind,context,11)(context,unknown,0,0);
        SET(7,full);
        if (!render(0)) return 11;
    } else {
        if (test==1) SET(16,tiny);
        if (!render(3)) return 12;
        SET(16,full);
        if (!render(4)) return 13;
    }
    SLOT(reset,context,110)(context);
    if (DROP(vs) || DROP(ps) || (unknown && DROP(unknown)) || DROP(vb) || DROP(ib) ||
        DROP(layout_obj) || DROP(rtv) || DROP(rt) || DROP(back)) return 14;
    return 0;
}

static int compute_loads(void) {
    object *cs,*storage,*stage,*view;
    if (CS(gather,cs) || SLOT(make,device,3)(device,&raw,0,&storage) ||
        SLOT(make,device,3)(device,&read,0,&stage) || UAV(storage,&uav,view)) return 15;
    SET_CS(cs);
    SLOT(uav_set,context,68)(context,7,1,&view,0);
    static const u32 first_lanes[]={0x3f000000,0x3f800000,0x3f000000,0,0x3f000000,0};
    for (u32 phase=0;phase<3;++phase) {
        object* bound=phase==0 ? full : phase==1 ? partial : 0;
        SET(71,bound);
        DISPATCH(1,1,1);
        COPY(stage,storage);
        mapping m;
        if (SLOT(map_fn,context,14)(context,stage,0,1,0,&m) || !m.data || m.row<32) return 16;
        u32 limit=phase==0 ? 8 : phase==1 ? 5 : 0;
        for (u32 i=0;i<8;++i) {
            u32 value=i>=2 && i<limit ? first_lanes[i-2] : 0;
            if (((u32*)m.data)[i]!=value) return 17;
        }
        SLOT(unmap,context,15)(context,stage,0);
    }
    SLOT(reset,context,110)(context);
    if (DROP(cs) || DROP(view) || DROP(storage) || DROP(stage)) return 18;
    return 0;
}

int entry(u32 test) {
    if (D3D11CreateDevice(0,1,0,0,0,0,7,&device,0,&context)) return 1;
    if (BUFFER(full_desc,values,full) || BUFFER(partial_desc,values,partial) ||
        BUFFER(tiny_desc,values,tiny)) return 2;
    int result=test==2 ? compute_loads() : raster(test);
    if (result) return result;
    if (DROP(full) || DROP(partial) || DROP(tiny) || DROP(context) || DROP(device)) return 19;
    return PRINT("DXBC indexed constants verified\n") ? 0 : 20;
}
