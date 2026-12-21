// Device atomics on two disjoint Texture2D mip views of one typeless
// allocation. Assertions derive from the SM5 atomic instruction contracts,
// without assuming an ordering between different groups.
#include "compute.h"
int _fltused;

typedef struct {
    u32 magic,digest[4],version,size,parts,offset[4];
    u32 input[4],output[4],stat,stat_size,stats[37];
    u32 shex,slen,words[256];
} kernel;
typedef struct { u32 format,dimension,first,count,flags; } raw_view;
#define GLOBAL 0x2000a
#define COLOR 0x11e000,2
#define SIGNED 0x11e000,6
#define LOG 0x11e000,7
#define XY(x,y) 0x4002,x,y,0,0
#define ADDRESS 0x100e46,0
#define SYNC 0x010028be
#define GUARD 0xaafecafe
#define LANES 256
#define FETCH 0x090000b4
#define CMPX 0x0e0000b9

static kernel parallel=CODE(
    GROUP(32,1,1),INPUT,0x0400189c,COLOR,0x4444,0x0400189c,SIGNED,0x3333,
    0x0300009d,LOG,0x02000068,3,
    0x06000001,0x100012,0,GLOBAL,0x4001,63,
    0x05000036,0x100022,0,0x4001,1,
    0x0600001e,0x100012,2,GLOBAL,0x4001,1,
    FETCH,0x100012,1,COLOR,ADDRESS,0x4001,1,
    CMPX,0x100022,1,COLOR,XY(66,2),0x4001,GUARD,0x10000a,2,
    // Invalid addresses must leave adjacent rows and other mips alone.
    0x0a0000ad,COLOR,XY(67,1),0x4001,1,
    0x0a0000ad,COLOR,XY(0,3),0x4001,1,
    0x0a0000ad,COLOR,XY(0xffffffff,0),0x4001,1,
    0x06000001,0x100012,0,GLOBAL,0x4001,7,
    0x0600001e,0x100022,2,GLOBAL,0x4001,0xffffff3f,
    0x070000af,SIGNED,ADDRESS,0x10001a,2,
    0x05000036,0x100022,0,0x4001,2,
    0x070000ae,SIGNED,ADDRESS,0x10001a,2,
    0x05000036,0x100022,0,0x4001,3,
    0x070000b1,SIGNED,ADDRESS,0x10001a,2,
    0x06000029,0x100012,0,GLOBAL,0x4001,3,
    0x070000a6,0x11e032,7,0x10000a,0,0x100e46,1,END
);

// Read from the previous dispatch, store, exchange, AND, compare/store,
// then load the result. All of these access the same physical view.
static const compute sequence=CODE(
    GROUP(1,1,1),0x0400189c,COLOR,0x4444,0x0300009d,LOG,0x02000068,2,
    0x0a0000a3,0x1000f2,0,XY(0,1),0x11ee46,2,
    0x0a0000a4,0x11e0f2,2,XY(65,0),0x100e46,0,
    SYNC,
    0x0c0000b8,0x100012,1,COLOR,XY(65,0),0x4001,0xff00ff00,
    0x0c0000b5,0x100022,1,COLOR,XY(65,0),0x4001,0x12344321,
    0x0c0000ac,COLOR,XY(65,0),0x4001,0x12004300,0x4001,0x4455ff00,
    SYNC,
    0x0a0000a3,0x1000c2,1,XY(65,0),0x11e306,2,
    0x070000a6,0x11e0f2,7,0x4001,0,0x100e46,1,END
);

static object *device,*context,*other,*data,*staged,*log,*log_copy;
static u32 source[3][6][138],raw[LANES][2],ranks[64];
static u32 winner;
static u32 expected_pixel(u32 level,u32 x,u32 y,u32 pass) {
    if (level==0 && x<8) {
        // Signed values in each bucket start at x-193 and end at x+55.
        if (y==1) return pass ? x-193 : 0x7fffffff;
        if (y==2) return pass ? x+55 : 0x80000000;
        if (y==3) return pass ? ((x-1)&7) : 0xffffffff;
    }
    if (level==1) {
        if (x<64 && y==1) return x+(pass ? 104 : 100);
        if (x==65 && !y && pass==2) return 0x4455ff00;
        if (x==66 && y==2 && pass) return winner;
    }
    return GUARD;
}

static int verify(u32 pass) {
    mapping map;
    COPY(staged,data);
    COPY(log_copy,log);
    for (u32 level=0;level<3;++level) {
        u32 width=134>>level,height=6>>level;
        if (SLOT(map_fn,context,14)(context,staged,level,1,0,&map) || !map.data || map.row<4*width) return 10;
        for (u32 y=0;y<height;++y) for (u32 x=0;x<width;++x) {
            const u32* row=(const u32*)((u8*)map.data+y*map.row);
            if (level==1 && pass==1 && x==66 && y==2) {
                winner=row[x];
                if (!winner || winner>LANES) return 11;
            }
            if (row[x]!=expected_pixel(level,x,y,pass)) return 12+level;
        }
        SLOT(unmap,context,15)(context,staged,level);
    }
    if (SLOT(map_fn,context,14)(context,log_copy,0,1,0,&map) || !map.data || map.row<sizeof(raw)) return 15;
    const u32* words=map.data;
    if (pass==1) {
        for (u32 i=0;i<LANES;++i) {
            u32 bucket=i&63,rank=words[2*i]-100-bucket;
            if (rank>=4 || (ranks[bucket]&(1u<<rank))) return 16;
            ranks[bucket]|=1u<<rank;
            if (words[2*i+1]!=(i+1==winner ? GUARD : winner)) return 17;
        }
    } else if (words[0]!=104 || words[1]!=0xff00ff00 || words[2]!=1 || words[3]!=0x4455ff00) return 18;
    SLOT(unmap,context,15)(context,log_copy,0);
    return 0;
}
static int reject(u32 op,u32 offset,u32 value) {
    for (u32 pos=2;pos<parallel.words[1];pos+=parallel.words[pos]>>24) {
        if (parallel.words[pos]!=op) continue;
        u32 saved=parallel.words[pos+offset];
        parallel.words[pos+offset]=value;
        u32 hr=CS(parallel,other);
        parallel.words[pos+offset]=saved;
        return hr!=0 && !other;
    }
    return 0;
}
int entry(void) {
    if (D3D11CreateDevice(0,1,0,0,0,0,7,&device,0,&context)) return 1;
    object *cs,*linear,*first,*second,*out;
    if (CS(parallel,cs) || CS(sequence,linear)) return 2;
    if (!reject(0x0400189c,3,0x5555) || !reject(0x0400189c,3,0x1111) ||
        !reject(FETCH,4,0) || !reject(CMPX,1,0x100032)) return 3;
    for (u32 fmt=41;fmt<=43;++fmt) {
        u32 pair[]={fmt,0};
        if (SLOT(check_feature,device,33)(device,3,pair,8) || (pair[1]&255)!=(fmt==41 ? 0xc0 : 0xff)) return 4;
    }
    const texture image={134,6,3,1,39,1,0,0,0x80},readback={134,6,3,1,42,1,0,3,0,0x20000};
    const initial upload[]={{source[0],552},{source[1],552},{source[2],552}};
    const uav_desc level0={43,4,0},level1={42,4,1};
    for (u32 n=0;n<3;++n) for (u32 y=0;y<6;++y) for (u32 x=0;x<138;++x)
        source[n][y][x]=expected_pixel(n,x,y,0);
    if (TEXTURE(image,upload,data) || TEXTURE(readback,0,staged) ||
        UAV(data,&level0,first) || UAV(data,&level1,second)) return 5;
    const buffer output={sizeof(raw),0,0x80,0,0x20},read={sizeof(raw),3,0,0x20000};
    const initial seed={raw};
    const raw_view desc={39,1,0,sizeof(raw)/4,1};
    if (BUFFER(output,seed,log) || SLOT(make,device,3)(device,&read,0,&log_copy) ||
        UAV(log,&desc,out)) return 6;
    SLOT(uav_set,context,68)(context,2,1,&second,0);
    SLOT(uav_set,context,68)(context,6,1,&first,0);
    SLOT(uav_set,context,68)(context,7,1,&out,0);
    SET_CS(cs);
    DISPATCH(LANES/32,1,1);
    int status=verify(1);
    if (status) return status;
    SET_CS(linear);
    DISPATCH(1,1,1);
    if ((status=verify(2))) return status;
    SLOT(reset,context,110)(context);
    if (DROP(cs) || DROP(linear) || DROP(first) || DROP(second) || DROP(out) || DROP(log) ||
        DROP(log_copy) || DROP(data) || DROP(staged) || DROP(context) || DROP(device)) return 7;
    return PRINT("DXBC texture atomics verified 257 lanes\n") ? 0 : 8;
}
