// One compute pass creates a GPU-resident indirect argument record. A
// second pass uses that buffer both as the argument record and an SRV.
// Validate guarded structured writes, raw tail handling and exact bits.
#include "compute.h"
int _fltused;

typedef struct { u32 format,dimension,first,count,flags; } write_view;
typedef struct { u32 format,dimension,first,count,flags,unused; } read_view;
typedef union { u32 bits[8]; float values[8]; } record;

#define RAW_U0 0x0300009d,0x11e000,0
#define SET_U(slot,obj) SLOT(uav_set,context,68)(context,slot,1,&obj,0)
#define SET_T(slot,obj) SLOT(set,context,67)(context,slot,1,&obj)
#define MAP(obj) SLOT(map_fn,context,14)(context,obj,0,1,0,&mapped)
#define UNMAP(obj) SLOT(unmap,context,15)(context,obj,0)
#define WRITE_ARGS 0x0a0000a6,0x11e0f2,0,0x4001,0,0x4002,3,1,1,0xfeedcafe
#define SENTINEL 0x55aa55aa
#define ARG_SENTINEL 0x76543210

// The fourth lane of this raw store lies beyond a three-DWORD view.
// The underlying buffer is larger, so the sentinel exercises view bounds.
static compute generate=CODE(GROUP(1,1,1),RAW_U0,WRITE_ARGS,END);

// Two float4s per input record. Reverse the second float4 and add it
// after scaling the first. Read a sliding raw window into the remaining
// lanes. Its partially out-of-view reads return zero per component.
static compute transform=CODE(
    GROUP(4,1,1),0x030000a1,0x107000,1,
    0x040000a2,0x107000,2,32,0x0400009e,0x11e000,3,32,
    INPUT,0x02000068,4,
    0x080000a7,0x1000f2,0,0x2000a,0x4001,0,0x107e46,2,
    0x080000a7,0x1000f2,1,0x2000a,0x4001,16,0x1071b6,2,
    0x0c000032,0x1000f2,0,0x100e46,0,0x4002,0x40000000,0xbf800000,0x3f000000,0x40800000,0x100e46,1,
    0x080000a8,0x11e0f2,3,0x2000a,0x4001,0,0x100e46,0,
    0x06000029,0x100012,2,0x2000a,0x4001,2,
    0x070000a5,0x1000f2,3,0x10000a,2,0x107e46,1,
    0x0a000057,0x1000f2,3,0x100e46,3,0x4002,0x7f800123,0x89abcdef,0xbadc0ffe,0,
    0x080000a8,0x11e072,3,0x2000a,0x4001,16,0x100e46,3,END
);

// Read through a UAV and exercise integer wrap and partial writes. A
// large unsigned offset must not wrap back into live memory.
static const compute mutate=CODE(
    GROUP(1,1,1),RAW_U0,0x02000068,2,
    0x070000a5,0x1000f2,0,0x4001,4,0x11ee46,0,
    0x070000a5,0x1000f2,1,0x4001,0xfffffffc,0x11ee46,0,
    0x0700001e,0x1000f2,0,0x100e46,0,0x100e46,1,
    0x0a00001e,0x1000f2,0,0x100e46,0,0x4002,7,0xffffffff,0x11111111,0x22222222,
    0x070000a6,0x11e0f2,0,0x4001,4,0x100e46,0,END
);

static const buffer raw={32,0,0x88,0,0x30},src={384,1,8,0,0x40,32},dst={384,0,0x80,0,0x40,32};
static const buffer other_stride={384,0,0x88,0,0x40,16};
static const buffer read_args={32,3,0,0x20000},read_result={384,3,0,0x20000};
static const write_view arg_out={39,1,2,3,1},data_out={0,1,1,10};
static const read_view arg_in={39,11,2,3,1},data_in={0,1,2,8};
static u32 initial_args[8];
static record sample[12],blank[12];
static const initial args_init={initial_args},src_init={sample},dst_init={blank};
static object *device,*context,*args,*input,*output,*read_a,*read_b,*wrong;
static object *arg_srv,*arg_uav,*input_srv,*output_uav,*wrong_srv,*wrong_uav;
static object *generator,*process,*patch,*other,*none;

static int args_equal(int changed) {
    mapping mapped;
    COPY(read_a,args);
    if (MAP(read_a) || !mapped.data || mapped.row<32) return 0;
    for (u32 i=0;i<8;++i) {
        u32 expected=ARG_SENTINEL;
        if (i==2) expected=3;
        if (i==3) expected=changed?8:1;
        if (i==4) expected=changed?0:1;
        if (((u32*)mapped.data)[i]!=expected) return 0;
    }
    UNMAP(read_a);
    return 1;
}

static int records_equal(int bound) {
    mapping mapped;
    COPY(read_b,output);
    if (MAP(read_b) || !mapped.data || mapped.row<384) return 0;
    for (u32 k=0;k<12;++k) {
        const record* r=(const record*)mapped.data+k;
        if (k==0 || k==11) {
            for (u32 i=0;i<8;++i) if (r->bits[i]!=SENTINEL) return 0;
            continue;
        }
        // SRV first element is 2. UAV first element is 1. The input
        // covers only eight records, and the last two loads must be zero.
        u32 n=k-1,j=n+2;
        if (n<8) {
            if (r->values[0]!=(float)(40+3*j) || r->values[1]!=27.0f ||
                r->values[2]!=27.0f+1.5f*j || r->values[3]!=(float)(28+5*j)) return 0;
        } else {
            for (u32 i=0;i<4;++i) if (r->values[i]!=0.0f) return 0;
        }
        u32 a=bound && n<3 ? (n==0?3:1) : 0;
        u32 b=bound && n<2 ? 1 : 0;
        u32 c=bound && n==0 ? 1 : 0;
        if (r->bits[4]!=(0x7f800123^a) || r->bits[5]!=(0x89abcdef^b) ||
            r->bits[6]!=(0xbadc0ffe^c) || r->bits[7]!=SENTINEL) return 0;
    }
    UNMAP(read_b);
    return 1;
}

int entry(u32 test) {
    if (D3D11CreateDevice(0,1,0,0,0,0,7,&device,0,&context)) return 1;
    for (u32 j=0;j<8;++j) initial_args[j]=ARG_SENTINEL;
    for (u32 i=0;i<12;++i) {
        for (u32 j=0;j<8;++j) blank[i].bits[j]=SENTINEL;
        sample[i].values[0]=(float)(1+i); sample[i].values[1]=(float)(4+i);
        sample[i].values[2]=(float)(6+i); sample[i].values[3]=(float)(2+i);
        sample[i].values[4]=(float)(20+i); sample[i].values[5]=(float)(24+i);
        sample[i].values[6]=(float)(31+i); sample[i].values[7]=(float)(38+i);
    }
    if (BUFFER(raw,args_init,args) || BUFFER(src,src_init,input) || BUFFER(dst,dst_init,output) ||
        BUFFER(other_stride,dst_init,wrong) || SLOT(make,device,3)(device,&read_args,0,&read_a) ||
        SLOT(make,device,3)(device,&read_result,0,&read_b)) return 2;
    buffer invalid=dst;
    invalid.stride=30;
    if (!BUFFER(invalid,dst_init,other) || other) return 3;
    invalid.stride=32; invalid.misc|=0x20;
    if (!BUFFER(invalid,dst_init,other) || other) return 4;
    invalid.misc=0x40; invalid.size=380;
    if (!BUFFER(invalid,dst_init,other) || other) return 5;
    const write_view over={39,1,6,3,1},bad_flags={39,1,2,3,0};
    const read_view wrap={0,1,~0u,2},mismatch={28,1,2,8};
    if (!UAV(args,&over,other) || other || !UAV(args,&bad_flags,other) || other ||
        !SRV(input,&wrap,other) || other || !SRV(input,&mismatch,other) || other ||
        !UAV(input,0,other) || other || !SRV(output,0,other) || other) return 6;
    if (UAV(args,&arg_out,arg_uav) || SRV(args,&arg_in,arg_srv) || SRV(input,&data_in,input_srv) ||
        UAV(output,&data_out,output_uav) || UAV(wrong,0,wrong_uav) || SRV(wrong,0,wrong_srv)) return 7;
    read_view read;
    write_view write;
    SLOT(describe,arg_srv,8)(arg_srv,&read);
    SLOT(describe,arg_uav,8)(arg_uav,&write);
    if (read.format!=39 || read.dimension!=11 || read.first!=2 || read.count!=3 || read.flags!=1 ||
        write.format!=39 || write.dimension!=1 || write.first!=2 || write.count!=3 || write.flags!=1) return 8;
    SLOT(describe,input_srv,8)(input_srv,&read);
    SLOT(describe,wrong_uav,8)(wrong_uav,&write);
    if (read.format || read.dimension!=1 || read.first!=2 || read.count!=8 ||
        write.format || write.dimension!=1 || write.first || write.count!=24 || write.flags) return 9;
    if (CS(generate,generator) || CS(transform,process) || CS(mutate,patch)) return 10;
    generate.words[10]=0x11e052; // holes are invalid in store_raw write masks
    if (!CS(generate,other) || other) return 11;
    generate.words[10]=0x11e0f2;
    transform.words[12]=5; // structured stride in bytes must be DWORD aligned
    if (!CS(transform,other) || other) return 12;
    transform.words[12]=32;
    if (test) {
        SET_CS(process);
        SET_T(1,arg_srv);
        SET_T(2,input_srv);
        SET_U(3,output_uav);
        if (test==1) SET_T(2,wrong_srv);
        if (test==2) SET_U(3,wrong_uav);
        if (test==3) SET_T(1,input_srv);
        if (test==4) SET_U(3,arg_uav);
        if (test==5) {
            SET_U(0,arg_uav);
            INDIRECT(args,8);
        }
        DISPATCH(3,1,1);
        return 13;
    }
    SET_U(0,arg_uav);
    SET_CS(generator);
    DISPATCH(1,1,1);
    SET_U(0,none);
    // No CPU map, readback or update of the indirect args between passes.
    SET_CS(process);
    SET_T(1,arg_srv);
    SET_T(2,input_srv);
    SET_U(3,output_uav);
    if (!DROP(input_srv) || !DROP(input) || !DROP(output_uav)) return 14;
    INDIRECT(args,8);
    if (!records_equal(1) || !args_equal(0)) return 15;
    SET_U(0,arg_uav); // removes the conflicting SRV
    SLOT(set,context,105)(context,1,1,&other);
    if (other) return 16;
    SET_CS(patch);
    DISPATCH(1,1,1);
    if (!args_equal(1)) return 17;
    SET_U(0,none);
    SET_CS(process);
    DISPATCH(3,1,1); // unbound raw SRV reads return zero
    if (!records_equal(0)) return 18;
    SLOT(reset,context,110)(context);
    if (DROP(generator) || DROP(process) || DROP(patch) || DROP(arg_uav) || DROP(arg_srv) ||
        DROP(args) || DROP(output) || DROP(read_a) || DROP(read_b) || DROP(wrong_srv) ||
        DROP(wrong_uav) || DROP(wrong) || DROP(context) || DROP(device)) return 19;
    return PRINT("DXBC structured and raw dispatch verified 832 bytes\n") ? 0 : 20;
}
