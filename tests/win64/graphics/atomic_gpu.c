// D3D11 §22.17 device UAV atomics. Results are invariant under thread
// scheduling. Original-value assertions use permutations, not thread order.
#include "compute.h"
int _fltused;

typedef struct {
    u32 magic,digest[4],version,size,parts,offset[4];
    u32 input[4],output[4],stat,stat_size,stats[37];
    u32 shex,slen,words[256];
} kernel;
typedef struct { u32 format,dimension,first,count,flags; } write_view;
#define GLOBAL 0x2000a
#define RAW 0x11e000,1
#define HIST 0x11e000,7
#define ADDRESS 0x100e46,2
#define ID 0x10003a,1
#define FETCH 0x090000b4
#define CMPX 0x0b0000b9
#define SYNC_GLOBAL_T 0x010048be
#define SYNC_GROUP_T 0x010028be
#define INITIAL 0x1234
#define GUARD 0xaafecafe
#define LANES 512
#define BINS 8

// Each lane writes {global rank, prior CAS word, prior exchange word,
// ID+1}. Following a UAV barrier each lane reads its peer's ID+1. A
// second barrier prevents early overwrites of these peer reads.
static kernel histogram=CODE(
    GROUP(64,1,1),INPUT,0x0300009d,RAW,0x0400009e,HIST,16,0x02000068,3,
    0x0600001e,0x100082,1,GLOBAL,0x4001,1,
    FETCH,0x100012,1,RAW,0x4001,0,0x4001,1,
    CMPX,0x100022,1,RAW,0x4001,4,0x4001,INITIAL,ID,
    0x090000b8,0x100042,1,RAW,0x4001,8,ID,
    0x06000001,0x100012,2,GLOBAL,0x4001,7,
    0x05000036,0x100022,2,0x4001,0,
    0x070000ad,HIST,ADDRESS,0x4001,1,
    0x05000036,0x100022,2,0x4001,4,
    0x070000ad,HIST,ADDRESS,ID,
    0x05000036,0x100022,2,0x4001,8,
    0x070000b0,HIST,ADDRESS,ID,
    0x05000036,0x100022,2,0x4001,12,
    0x070000b1,HIST,ADDRESS,ID,
    0x06000057,0x100022,0,GLOBAL,0x4001,1,
    0x06000029,0x100012,0,GLOBAL,0x4001,4,
    0x07000029,0x100022,0,0x10001a,0,0x4001,4,
    0x0700001e,0x100032,0,0x100e46,0,0x4001,16,
    0x070000a6,0x11e0f2,1,0x10000a,0,0x100e46,1,
    SYNC_GLOBAL_T,
    0x070000a5,0x100082,1,0x10001a,0,0x11ee46,1,
    SYNC_GROUP_T,
    0x070000a6,0x11e0f2,1,0x10000a,0,0x100e46,1,
    // Both addresses are outside the view but inside its resource.
    0x070000ad,RAW,0x4001,16+LANES*16,0x4001,1,
    0x0a0000ad,HIST,0x4002,BINS,0,0,0,0x4001,1,END
);
#define IMM(op,lane,value) op,0x100002|(16u<<(lane)),0,RAW,0x4001,0,0x4001,value
#define SIMPLE(op,value) op,RAW,0x4001,0,0x4001,value
#define RESULT(offset) 0x070000a6,0x11e0f2,1,0x4001,offset,0x100e46,0
// One invocation forces both pass and fail for compare/store and
// compare/exchange, and distinguishes signed from unsigned min/max.
static const kernel sequence=CODE(
    GROUP(1,1,1),0x0300009d,RAW,0x02000068,1,
    CMPX,0x100012,0,RAW,0x4001,0,0x4001,0xdeadbeef,0x4001,123,
    CMPX,0x100022,0,RAW,0x4001,0,0x4001,0xbeefface,0x4001,0x80000000,
    0x090000ac,RAW,0x4001,0,0x4001,1,0x4001,7,
    IMM(0x090000b8,2,0x55aa00ff),
    0x090000ac,RAW,0x4001,0,0x4001,0x55aa00ff,0x4001,0xa55ac33c,
    IMM(FETCH,3,0xffffffff),RESULT(16),
    IMM(0x090000b5,0,0x00ff00ff),IMM(0x090000b6,1,0x0f000f00),
    IMM(0x090000b7,2,0xff00ff00),IMM(0x090000ba,3,0xfffffff8),RESULT(32),
    IMM(0x090000bb,0,0xffffff00),IMM(0x090000bc,1,42),
    IMM(0x090000bd,2,42),IMM(FETCH,3,0xffffffd6),RESULT(48),
    SIMPLE(0x070000aa,0x8400000f),SIMPLE(0x070000ab,0x04000000),
    SIMPLE(0x070000a9,0x8000000c),SIMPLE(0x070000ae,0xffffff80),
    SIMPLE(0x070000af,0xffffff70),END
);
static const u32 expected[]={
    0xffffff70,GUARD,GUARD,GUARD,
    0xbeefface,0xbeefface,0x80000000,0xa55ac33c,
    0xa55ac33b,0x005a003b,0x0f5a0f3b,0xf05af03b,
    0xfffffff8,0xffffff00,0xffffff00,42
};
typedef struct { object *gpu,*stage,*view; u32 bytes; } store;
static object *device,*context,*other;
static u32 scratch[4*LANES+8],buckets[4*(BINS+2)];
static u8 ranks[LANES],exchanges[LANES+1];

static int create(store* s,const u32* data,u32 bytes,u32 structured,u32 slot) {
    buffer gpu={bytes,0,0x80,0,structured?0x40:0x20,structured?16:0};
    buffer read={bytes,3,0,0x20000};
    write_view view=structured ? (write_view){0,1,1,BINS} : (write_view){39,1,2,bytes/4-4,1};
    initial seed={data};
    s->bytes=bytes;
    if (BUFFER(gpu,seed,s->gpu) || SLOT(make,device,3)(device,&read,0,&s->stage) ||
        UAV(s->gpu,&view,s->view)) return 0;
    SLOT(uav_set,context,68)(context,slot,1,&s->view,0);
    return 1;
}
static const u32* readback(store* s,u32 padding) {
    COPY(s->stage,s->gpu);
    mapping m;
    if (SLOT(map_fn,context,14)(context,s->stage,0,1,0,&m) || !m.data || m.row<s->bytes) return 0;
    const u32* data=(const u32*)m.data;
    for (u32 i=0;i<padding;++i)
        if (data[i]!=GUARD || data[s->bytes/4-i-1]!=GUARD) return 0;
    return data+padding;
}
static int release(store* s) {
    SLOT(unmap,context,15)(context,s->stage,0);
    return !DROP(s->view) && !DROP(s->gpu) && !DROP(s->stage);
}

static int verify(const u32* words,const u32* bins) {
    if (!words || !bins || words[0]!=LANES || words[3]!=GUARD) return 0;
    u32 winner=words[1],last=words[2];
    if (!winner || winner>LANES || !last || last>LANES) return 0;
    exchanges[last]=1;
    for (u32 i=0;i<LANES;++i) {
        const u32* entry=words+4+4*i;
        u32 rank=entry[0],prior=entry[2];
        if (rank>=LANES || ranks[rank] || prior>LANES || exchanges[prior] || prior==i+1) return 0;
        if (entry[1]!=(i+1==winner ? INITIAL : winner) || entry[3]!=(i^1u)+1) return 0;
        ranks[rank]=1;
        exchanges[prior]=1;
    }
    for (u32 i=0;i<BINS;++i,bins+=4) {
        const u32 count=LANES/BINS,first=i+1,last=first+LANES-BINS;
        if (bins[0]!=count || bins[1]!=count*(first+last)/2 || bins[2]!=last || bins[3]!=first) return 0;
    }
    return 1;
}

static int reject(u32 op,u32 offset,u32 value) {
    for (u32 pos=2;pos<histogram.words[1];pos+=histogram.words[pos]>>24) {
        if (histogram.words[pos]!=op) continue;
        u32 saved=histogram.words[pos+offset];
        histogram.words[pos+offset]=value;
        u32 hr=CS(histogram,other);
        histogram.words[pos+offset]=saved;
        return hr!=0 && !other;
    }
    return 0;
}

int entry(void) {
    if (D3D11CreateDevice(0,1,0,0,0,0,7,&device,0,&context)) return 1;
    object *parallel,*linear;
    if (CS(histogram,parallel) || CS(sequence,linear)) return 2;
    if (!reject(FETCH,1,0x100032) || !reject(CMPX,3,0x107000) ||
        !reject(CMPX,4,8) || !reject(CMPX,4,6) ||
        !reject(SYNC_GLOBAL_T,0,0x010068be) || !reject(SYNC_GROUP_T,0,0x010008be)) return 3;
    for (u32 i=0;i<4*LANES+8;++i) scratch[i]=GUARD;
    for (u32 i=0;i<4*(BINS+2);++i) buckets[i]=GUARD;
    scratch[2]=scratch[4]=0; scratch[3]=INITIAL;
    for (u32 i=0;i<BINS;++i) {
        buckets[4+4*i]=buckets[5+4*i]=buckets[6+4*i]=0;
        buckets[7+4*i]=0xffffffff;
    }
    store data,hist;
    if (!create(&data,scratch,sizeof(scratch),0,1) || !create(&hist,buckets,sizeof(buckets),1,7)) return 4;
    SET_CS(parallel);
    DISPATCH(LANES/64,1,1);
    const u32* raw=readback(&data,2);
    const u32* bins=readback(&hist,4);
    if (!verify(raw,bins)) return 5;
    SLOT(reset,context,110)(context);
    if (!release(&data) || !release(&hist) || DROP(parallel)) return 6;
    scratch[2]=0xbeefface; scratch[3]=scratch[4]=GUARD;
    if (!create(&data,scratch,80,0,1)) return 7;
    SET_CS(linear);
    DISPATCH(1,1,1);
    const u32* found=readback(&data,2);
    if (!found) return 8;
    for (u32 i=0;i<16;++i) if (found[i]!=expected[i]) return 9;
    SLOT(reset,context,110)(context);
    if (!release(&data) || DROP(linear) || DROP(context) || DROP(device)) return 10;
    return PRINT("DXBC device atomics verified 512 lanes\n") ? 0 : 11;
}
