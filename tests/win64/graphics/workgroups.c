// D3D11 Functional Specification §22.3.45-46, §22.17 (sync,
// atomic_iadd and imm_atomic_iadd). No ordering between peers is assumed.
#include "compute.h"
int _fltused;

typedef struct {
    u32 magic,digest[4],version,size,parts,offset[4];
    u32 input[4],output[4],stat,stat_size,stats[37];
    u32 shex,slen,words[192];
} work_shader;
typedef struct { u32 format,dimension,first,count,flags; } raw_view;
#define SYNC_GT 0x010018be
#define LOCAL 0x24001
#define GROUP_ID 0x2100a
#define GLOBAL 0x2000a
#define ENDIF 0x01000015
#define RAW 0x0400009f
#define STRUCTURED 0x050000a0
#define IADD 0x070000ad
#define FETCH_ADD 0x090000b4

// g0 is a raw sum seeded with the group number + 3. g17 holds
// four {count, sum_of_local_indices} records. Every lane returns
// its group total, its bucket count and sum, and its own unique
// rank in that bucket. A second dispatch repeats the same work.
static work_shader reduce=CODE(
    GROUP(32,1,1),INPUT,0x0200005f,0x21012,0x0200005f,LOCAL,
    0x0300009d,0x11e000,7,RAW,0x11f000,0,4,STRUCTURED,0x11f000,17,8,4,
    0x02000068,3,
    0x0600001e,0x100012,0,GROUP_ID,0x4001,3,
    0x0200001f,LOCAL,
        0x070000a6,0x11f012,0,0x4001,0,0x10000a,0,
    ENDIF,
    0x0600004f,0x100022,0,LOCAL,0x4001,4,
    0x0304001f,0x10001a,0,
        0x080000a8,0x11f032,17,LOCAL,0x4001,0,0x4001,0,
    ENDIF,
    SYNC_GT,
    0x06000001,0x100012,2,LOCAL,0x4001,3,
    0x05000036,0x100022,2,0x4001,0,
    0x0600001e,0x100042,0,GLOBAL,0x4001,1,
    IADD,0x11f000,0,0x4001,0,0x10002a,0,
    FETCH_ADD,0x100082,1,0x11f000,17,0x100e46,2,0x4001,1,
    0x05000036,0x100022,2,0x4001,4,
    0x060000ad,0x11f000,17,0x100e46,2,LOCAL,
    SYNC_GT,
    0x070000a5,0x100012,1,0x4001,0,0x11fe46,0,
    0x090000a7,0x100062,1,0x10000a,2,0x4001,0,0x11f106,17,
    0x06000029,0x100082,0,GLOBAL,0x4001,4,
    0x070000a6,0x11e0f2,7,0x10003a,0,0x100e46,1,END
);
static const compute divergent=CODE(
    GROUP(8,1,1),0x0200005f,LOCAL,0x0300009d,0x11e000,7,
    0x0200001f,LOCAL,SYNC_GT,ENDIF,
    0x070000a6,0x11e012,7,0x4001,0,0x4001,1,END
);
static object *device,*context,*other;

static int reject(u32 op,u32 offset,u32 value) {
    for (u32 slot=2;slot<reduce.words[1];slot+=reduce.words[slot]>>24) {
        if (reduce.words[slot]!=op) continue;
        u32 saved=reduce.words[slot+offset];
        reduce.words[slot+offset]=value;
        u32 hr=CS(reduce,other);
        reduce.words[slot+offset]=saved;
        return hr!=0 && !other;
    }
    return 0;
}

static int verify(const u32* data,u32 width,u32 groups) {
    u32 count=width/4;
    for (u32 group=0;group<groups;++group) {
        u32 sum=group+3+width*(width+1)/2+group*width*width;
        u32 seen[4]={0};
        for (u32 i=0;i<width;++i,data+=4) {
            u32 bucket=i%4,rank=data[3];
            if (data[0]!=sum || data[1]!=count || data[2]!=count*(bucket+2*(count-1))) return 0;
            // Each fetch-add must observe a distinct prior value, in
            // any order. Count lanes and bound the shift before use.
            if (rank>=count || (seen[bucket]&(1u<<rank))) return 0;
            seen[bucket]|=1u<<rank;
        }
    }
    return 1;
}

#define SENTINEL 0xfedcbau
static u32 scratch[4*128*5+4];
static int run(u32 width,u32 groups,u32 passes) {
    u32 words=4*width*groups,bytes=4*(words+4);
    for (u32 j=0;j<words+4;++j) scratch[j]=SENTINEL;
    initial seed={scratch};
    buffer raw={bytes,0,0x80,0,0x20},read={bytes,3,0,0x20000};
    raw_view uav={39,1,2,words,1};
    object *cs,*storage,*stage,*view;
    reduce.words[3]=width;
    // The wider case places the last record exactly at the end of
    // the 32 KiB TGSM budget. Slot numbering does not add padding.
    reduce.words[18]=width==128 ? 32768-4*8 : 4;
    if (CS(reduce,cs)) return 2;
    if (BUFFER(raw,seed,storage) || SLOT(make,device,3)(device,&read,0,&stage) ||
        UAV(storage,&uav,view)) return 3;
    SLOT(uav_set,context,68)(context,7,1,&view,0);
    SET_CS(cs);
    for (u32 i=0;i<passes;++i) {
        DISPATCH(groups,1,1);
        COPY(stage,storage);
        mapping map;
        if (SLOT(map_fn,context,14)(context,stage,0,1,0,&map) || !map.data || map.row<bytes) return 4;
        u32* data=(u32*)map.data;
        if (data[0]!=SENTINEL || data[1]!=SENTINEL ||
            data[words+2]!=SENTINEL || data[words+3]!=SENTINEL) return 5;
        if (!verify(data+2,width,groups)) return 6;
        SLOT(unmap,context,15)(context,stage,0);
    }
    SLOT(reset,context,110)(context);
    return DROP(cs) || DROP(view) || DROP(storage) || DROP(stage) ? 7 : 0;
}

int entry(void) {
    if (D3D11CreateDevice(0,1,0,0,0,0,7,&device,0,&context)) return 1;
    int result=run(32,7,2);
    if (!result) result=run(128,5,1);
    if (result) return result;
    reduce.words[18]=4;
    if (!reject(RAW,3,0) || !reject(RAW,3,6) || !reject(RAW,3,32768) ||
        !reject(STRUCTURED,2,0) || !reject(STRUCTURED,2,8192) ||
        !reject(STRUCTURED,3,6) || !reject(STRUCTURED,4,0xffffffff) ||
        !reject(STRUCTURED,4,0) || !reject(IADD,2,6) ||
        !reject(FETCH_ADD,1,0x1000f2) || !reject(FETCH_ADD,4,0x2000) ||
        !reject(SYNC_GT,0,0x010000be) || !CS(divergent,other) || other) return 8;
    if (DROP(context) || DROP(device)) return 9;
    return PRINT("DXBC workgroups verified 1088 lanes\n") ? 0 : 10;
}
