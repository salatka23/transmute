// SM5 condition codes, discard and control flow with divergent lanes in
// vertex, fragment and compute. All declarations are SDK-free.
#include "compute.h"
int _fltused;

typedef struct {
    u32 magic,digest[4],version,size,parts,offset[3];
    u32 isgn,ilen; signature input;
    u32 osgn,olen; signature output;
    u32 shex,slen,words[320];
} program5;
typedef struct { u32 kind,flags; } query_desc;
typedef u32 (*make_query)(object*,const query_desc*,object**);
typedef u32 (*get_data)(object*,object*,void*,u32,u32);

#define SHADER(stage,...) 0x58454853,4*WORDS(__VA_ARGS__),{stage,WORDS(__VA_ARGS__),__VA_ARGS__}
#define TARGET OUTPUT,{1,8,{{56,0,64,3,0,15}},"SV_Target"}
#define ONE 0x3f800000
#define ELSE 0x01000012
#define ENDIF 0x01000015
#define IF_NZ 0x0304001f
#define IF_Z 0x0300001f
#define DECLARE_COLOR 0x03000065,0x1020f2,0
#define DECLARE_RASTER 0x04002064,0x101032,0,1,DECLARE_COLOR,0x02000068,3
#define VERTEX \
    0x0300005f,0x1010f2,0, 0x04000067,0x1020f2,0,1, \
    IF_NZ,0x4001,0x80000000, 0x05000036,0x1020f2,0,0x101e46,0, \
    ELSE,0x05000036,0x1020f2,0,0x4001,0, ENDIF,END
// The sign bit on -0 satisfies a bitwise nonzero test.
static const program5 pass={
    HEADER(WORDS(VERTEX)),{1,8,{{56,0,0,3,0,0xf0f}},"POSITION"},
    OUTPUT,{1,8,{{56,0,1,3,0,15}},"SV_Position"},SHADER(0x10050,VERTEX)
};

// A 17x11 grid. Discard if (x+y)%4 == 0. Nested IF/ELSE and a
// componentwise MOVC produce four regions on the remaining pixels.
#define TILE \
    DECLARE_RASTER, \
    0x0500001c,0x100032,0,0x101e46,0, \
    0x0700001e,0x100042,0,0x10000a,0,0x10001a,0, \
    0x07000001,0x100082,0,0x10002a,0,0x4001,3, \
    0x0300000d,0x10003a,0, \
    0x0700004f,0x100012,1,0x10000a,0,0x4001,8, \
    IF_NZ,0x10000a,1, \
        0x07000031,0x100022,1,0x10101a,0,0x4001,0x40a00000, \
        IF_Z,0x10001a,1, \
            0x08000036,0x1000f2,2,0x4002,ONE,0,0,ONE, \
        ELSE, \
            0x08000036,0x1000f2,2,0x4002,0,ONE,0,ONE, \
        ENDIF, \
    ELSE, \
        0x07000050,0x100022,1,0x10001a,0,0x4001,6, \
        0x0f000037,0x1000f2,2,0x10001a,1,0x4002,0,0,ONE,ONE,0x4002,ONE,ONE,0,ONE, \
    ENDIF, \
    0x05000036,0x1020f2,0,0x100e46,2,END
static const program5 tile={
    HEADER(WORDS(TILE)),{1,8,{{56,0,1,3,0,0x30f}},"SV_Position"},TARGET,SHADER(0x50,TILE)
};

// Comparisons: +0 == -0, NaN != NaN, NaN >= -Inf is false, and
// denormal inputs flush to zero. True is an all-ones DWORD.
#define SPECIAL \
    DECLARE_COLOR,0x02000068,1, \
    0x07000018,0x100012,0,0x4001,0,0x4001,0x80000000, \
    0x07000039,0x100022,0,0x4001,0x7fc00000,0x4001,0x7fc00000, \
    0x0700001d,0x100042,0,0x4001,0x7fc00000,0x4001,0xff800000, \
    0x07000018,0x100082,0,0x4001,1,0x4001,0, \
    0x07000020,0x1000f2,0,0x100e46,0,0x4001,0xffffffff, \
    0x09000037,0x1020f2,0,0x100e46,0,0x4001,ONE,0x4001,0,END
static const program5 special={
    HEADER(WORDS(SPECIAL)),{0,8},TARGET,SHADER(0x50,SPECIAL)
};

// No write to r0 on the implicit false path. A compiler that unions
// written masks at ENDIF would incorrectly accept this use.
#define MISSING \
    DECLARE_RASTER,IF_NZ,0x10100a,0,0x05000036,0x1000f2,0,0x4001,ONE,ENDIF, \
    0x05000036,0x1020f2,0,0x100e46,0,END
static program5 missing={
    HEADER(WORDS(MISSING)),{1,8,{{56,0,1,3,0,0x30f}},"SV_Position"},TARGET,SHADER(0x50,MISSING)
};
static program5 nested={HEADER(0),{0,8},TARGET,0x58454853};

// Signed comparisons and MOVC in a compute group. A mask compares
// (thread_index - 4) with zero and selects a raw integer payload.
static compute classify=CODE(
    GROUP(8,1,1),INPUT,0x0300009d,0x11e000,0,0x02000068,3,
    0x06000029,0x100012,1,0x2000a,0x4001,2,
    0x0600001e,0x100012,0,0x2000a,0x4001,0xfffffffc,
    0x07000022,0x100022,0,0x10000a,0,0x4001,0,
    IF_NZ,0x10001a,0,
        0x05000036,0x100012,2,0x4001,0xaaaaaaaa,
    ELSE,
        0x07000027,0x100042,0,0x10000a,0,0x4001,2,
        0x09000037,0x100012,2,0x10002a,0,0x4001,0xbbbbbbbb,0x4001,0xcccccccc,
    ENDIF,
    0x070000a6,0x11e012,0,0x10000a,1,0x10000a,2,END
);
typedef struct { u32 format,dimension,first,count,flags; } raw_view;
#define PS(code,out) SLOT(shader,device,15)(device,&code.magic,code.size,0,&out)
#define DRAW() SLOT(indexed,context,12)(context,6,1,1)
static object *device,*context,*vb,*ib,*vs,*ps,*ps2,*cs,*other,*inputs;
static object *rt,*rtv,*image,*query,*records,*readback,*view;
static const texture target_desc={17,11,1,1,28,1,0,0,0x20},read_desc={17,11,1,1,28,1,0,3,0,0x20000};
static const buffer output={32,0,0x80,0,0x20},stage={32,3,0,0x20000};
static const raw_view uav={39,1,0,8,1};
static const viewport port={0,0,17,11,0,1};
static const float purple[]={1,0,1,1};
static const query_desc samples={1};

static int compare_image(int pass2) {
    mapping mapped;
    COPY(image,rt);
    if (SLOT(map_fn,context,14)(context,image,0,1,0,&mapped) || !mapped.data || mapped.row<68) return 0;
    for (u32 y=0;y<11;++y) for (u32 x=0;x<17;++x) {
        const u32* row=(const u32*)((u8*)mapped.data+y*mapped.row);
        u32 expected=0xff00ffff;
        if (!pass2) {
            if ((x+y)%4==0) expected=0xffff00ff;
            else if (x<8) expected=y<5 ? 0xff00ff00 : 0xff0000ff;
            else if (y>=6) expected=0xffff0000;
        }
        if (row[x]!=expected) return 0;
    }
    SLOT(unmap,context,15)(context,image,0);
    return 1;
}

// Validation-only creation must accept exactly 64 nested blocks, and
// reject the 65th, an orphan ELSE, multiple ELSEs or an unclosed IF.
static u32 validate(u32 depth,u32 malformed) {
    u32* w=nested.words;
    u32 n=0;
    w[n++]=0x50; w[n++]=0;
    w[n++]=0x03000065; w[n++]=0x1020f2; w[n++]=0;
    for (u32 i=0;i<depth;++i) {
        w[n++]=IF_Z; w[n++]=0x4001; w[n++]=0;
    }
    if (malformed==1 || malformed==2) w[n++]=ELSE;
    if (malformed==2) w[n++]=ELSE;
    for (u32 i=(malformed==3);i<depth;++i) w[n++]=ENDIF;
    w[n++]=0x05000036; w[n++]=0x1020f2; w[n++]=0; w[n++]=0x4001; w[n++]=ONE;
    w[n++]=END;
    w[1]=n; nested.slen=n*4; nested.size=244+n*4;
    return SLOT(shader,device,15)(device,&nested.magic,nested.size,0,0);
}

int entry(void) {
    if (D3D11CreateDevice(0,1,0,0,0,0,7,&device,0,&context)) return 1;
    if (SLOT(shader,device,12)(device,&pass.magic,pass.size,0,&vs) ||
        PS(tile,ps) || PS(special,ps2) || CS(classify,cs)) return 2;
    if (!PS(missing,other) || other || validate(64,0)!=1 || validate(65,0)==1 ||
        validate(0,1)==1 || validate(1,2)==1 || validate(1,3)==1) return 3;
    classify.words[32]=0x0304000d; // discard is illegal in compute shaders
    if (!CS(classify,other) || other) return 4;
    if (SLOT(make_layout,device,11)(device,layout,1,&pass.magic,pass.size,&inputs) ||
        BUFFER(vdesc,vdata,vb) || BUFFER(i16,data16,ib) || TEXTURE(target_desc,0,rt) ||
        TEXTURE(read_desc,0,image) || SLOT(make,device,9)(device,rt,0,&rtv) ||
        SLOT(make_query,device,24)(device,&samples,&query)) return 5;
    u32 stride=32,offset=0;
    SLOT(ia,context,17)(context,inputs);
    SLOT(vertex_buffer,context,18)(context,0,1,&vb,&stride,&offset);
    SLOT(index_buffer,context,19)(context,ib,57,2);
    SLOT(topology,context,24)(context,4);
    SLOT(bind,context,11)(context,vs,0,0);
    SLOT(bind,context,9)(context,ps,0,0);
    SLOT(set_viewport,context,44)(context,1,&port);
    SLOT(target,context,33)(context,1,&rtv,0);
    SLOT(clear,context,50)(context,rtv,purple);
    SLOT(ia,context,27)(context,query);
    DRAW();
    SLOT(ia,context,28)(context,query);
    u64 coverage=0;
    if (SLOT(get_data,context,29)(context,query,&coverage,8,0) || coverage!=140) return 6;
    if (!compare_image(0)) return 7;
    SLOT(bind,context,9)(context,ps2,0,0);
    SLOT(clear,context,50)(context,rtv,purple);
    DRAW();
    if (!compare_image(1)) return 8;
    if (SLOT(make,device,3)(device,&output,0,&records) || SLOT(make,device,3)(device,&stage,0,&readback) ||
        UAV(records,&uav,view)) return 9;
    SET_CS(cs);
    SLOT(uav_set,context,68)(context,0,1,&view,0);
    DISPATCH(1,1,1);
    COPY(readback,records);
    mapping m;
    if (SLOT(map_fn,context,14)(context,readback,0,1,0,&m) || !m.data || m.row<32) return 10;
    for (u32 i=0;i<8;++i) {
        const u32 expected=i<4 ? 0xaaaaaaaa : i==6 ? 0xcccccccc : 0xbbbbbbbb;
        if (((const u32*)m.data)[i]!=expected) return 11;
    }
    SLOT(unmap,context,15)(context,readback,0);
    SLOT(reset,context,110)(context);
    if (DROP(vb) || DROP(ib) || DROP(vs) || DROP(ps) || DROP(ps2) || DROP(cs) || DROP(inputs) ||
        DROP(rtv) || DROP(rt) || DROP(image) || DROP(query) || DROP(view) || DROP(records) ||
        DROP(readback) || DROP(context) || DROP(device)) return 12;
    return PRINT("DXBC flow verified 374 pixels, 140 covered samples and 8 words\n") ? 0 : 13;
}
