// Execute a full-screen triangle, including draws without an input layout.
// The D3D11.3 spec 8.4.2 and 8.6.2 define generated IDs independently of
// the input-assembly offsets. PS position addresses pixel centers.
#include "quad.h"
int _fltused;

typedef void (*draw)(object*,u32,u32);
typedef void (*instanced)(object*,u32,u32,u32,u32);
typedef void (*indirect)(object*,object*,u32);
typedef void (*update)(object*,object*,u32,void*,const void*,u32,u32);
typedef struct {
    u32 magic,digest[4],version,size,parts,offset[3];
    u32 isgn,ilen; signature input;
    u32 osgn,olen; signature output;
    u32 shdr,slen,words[96];
} shader_code;
_Static_assert(__builtin_offsetof(shader_code,words)==244,"shader offsets");
#define COUNT(...) (2+sizeof((const u32[]){__VA_ARGS__})/sizeof(u32))
#define CODE(stage,...) 0x52444853,4*COUNT(__VA_ARGS__),{stage,COUNT(__VA_ARGS__),__VA_ARGS__}
#define VS_OUT OUTPUT,{2,8,{{56,0,1,3,0,15},{72,0,0,3,1,0xe01}},"SV_Position","TEXCOORD"}
#define PS_OUT OUTPUT,{1,8,{{56,0,64,3,0,15}},"SV_Target"}
#define DECLARE_INST_AND_POS \
    0x04000060,0x101012,1,8, 0x04000067,0x1020f2,0,1, \
    0x03000065,0x102012,1, 0x02000068,1
// Turn a zero-based instance number into a distinct, uniformly
// interpolated value. Last instance wins without any depth buffer.
#define ALPHA \
    0x05000056,0x100012,0,0x10100a,1, \
    0x09000032,0x102012,1,0x10000a,0,0x4001,0x3e800000,0x4001,0x3e800000, \
    0x0100003e
// and r0.xy, v0.xxxx, l(1,2,0,0); utof; mad o0.xy
// (0,1,2) -> (-1,+1), (+3,+1), (-1,-3).
#define GENERATED \
    0x04000060,0x101012,0,6, DECLARE_INST_AND_POS, \
    0x0a000001,0x100032,0,0x10100a,0,0x4002,1,2,0,0, \
    0x05000056,0x100032,0,0x100e46,0, \
    0x0f000032,0x102032,0,0x100e46,0,0x4002,0x40800000,0xc0000000,0,0,0x4002,0xbf800000,0x3f800000,0,0, \
    0x08000036,0x1020c2,0,0x4002,0,0,0,0x3f800000, ALPHA
static shader_code generated={
    HEADER(COUNT(GENERATED)),{2,8,{{56,0,6,1,0,0x101},{72,0,8,1,1,0x101}},"SV_VertexID","SV_InstanceID"},
    VS_OUT,CODE(0x10040,GENERATED)
};

#define MIXED \
    0x0300005f,0x1010f2,0, DECLARE_INST_AND_POS, \
    0x05000036,0x1020f2,0,0x101e46,0, ALPHA
static const shader_code mixed={
    HEADER(COUNT(MIXED)),{2,8,{{56,0,0,3,0,0xf0f},{72,0,8,1,1,0x101}},"POSITION","SV_InstanceID"},
    VS_OUT,CODE(0x10040,MIXED)
};

#define POSITION 0x04002064,0x101032,0,1
#define ADDRESS \
    0x03000065,0x1020f2,0, 0x02000068,1, \
    0x0500001c,0x100032,0,0x101e46,0, \
    0x06000036,0x1000c2,0,0x208e46,0,0
// Integer Load from t2 at (uint2(position.xy),layer,mip), then .bgra.
// No sampler is declared or bound anywhere in this program.
#define SHOW_ID \
    0x04000059,0x208e46,0,1, 0x04001858,0x107000,2,0x5555, \
    POSITION, 0x03001062,0x101012,1, ADDRESS, \
    0x0700002d,0x102072,0,0x100e46,0,0x107c66,2, \
    0x05000036,0x102082,0,0x10100a,1, 0x0100003e
static const shader_code show_id={
    HEADER(COUNT(SHOW_ID)),{2,8,{{56,0,1,3,0,0x30f},{72,0,0,3,1,0x101}},"SV_Position","TEXCOORD"},
    PS_OUT,CODE(0x40,SHOW_ID)
};
#define LOAD(kind) \
    0x04000059,0x208e46,0,1,kind,0x107000,2,0x5555, \
    POSITION,ADDRESS,0x0700002d,0x1020f2,0,0x100e46,0,0x107c66,2,0x0100003e
#define PS(kind) { HEADER(COUNT(LOAD(kind))),{1,8,{{56,0,1,3,0,0x30f}},"SV_Position"}, \
    PS_OUT,CODE(0x40,LOAD(kind)) }
static shader_code load2d=PS(0x04001858),load_array=PS(0x04004058);

// Corner cases of FTOU, FTOI and ITOF with signed overflow, NaN and
// truncation. Store the integer results in shader registers without
// converting them to float between operations. The pixel is (1,.5,0,1).
#define CONVERT \
    0x03000065,0x1020f2,0, 0x02000068,1, \
    0x0800001c,0x100012,0,0x4002,0x7f800000,0,0,0, \
    0x0800001b,0x1000e2,0,0x4002,0,0xc03fffff,0x7fc00000,0xff800000, \
    0x0500002b,0x1000f2,0,0x100e46,0, \
    0x0a000038,0x1020f2,0,0x100e46,0,0x4002,0xbf800000,0xbe800000,0x3f800000,0xb0000000, \
    0x0100003e
static const shader_code convert={
    HEADER(COUNT(CONVERT)),{0,8,{{0}},"",""},PS_OUT,CODE(0x40,CONVERT)
};

#define VS(code,out) SLOT(shader,device,12)(device,&code.magic,code.size,0,&out)
#define PSH(code,out) SLOT(shader,device,15)(device,&code.magic,code.size,0,&out)
#define LAYOUT(code,n,out) SLOT(make_layout,device,11)(device,layout,n,&code.magic,code.size,&out)
#define SET_VS(sh) SLOT(bind,context,11)(context,sh,0,0)
#define SET_PS(sh) SLOT(bind,context,9)(context,sh,0,0)
#define BIND(sh) SLOT(set,context,8)(context,2,1,&sh)
#define DRAW() SLOT(draw,context,13)(context,3,5)
#define INST(n) SLOT(instanced,context,21)(context,3,n,7,9)
#define UPDATE() SLOT(update,context,48)(context,cb,0,0,address,0,0)
static const texture target_desc={10,6,1,1,28,1,0,0,0x20},stage_desc={10,6,1,1,28,1,0,3,0,0x20000};
static const texture rgb_desc={8,4,1,1,28,1,0,1,8},r8_desc={8,4,1,1,61,1,0,1,8};
static const texture array_desc={8,4,2,2,28,1,0,1,8};
static const viewport port={0,0,10,6,0,1};
static const float sentinel[]={1,0,1,1};
static const float triangle[][4]={{0},{-1,1,0,1},{3,1,0,1},{-1,-3,0,1}};
static const u32 commands[]={3,2,6,11};
static u32 address[4];
static const buffer vbuf={sizeof(triangle),1,1},constants={16,0,4},arguments={16,0,0,0,0x10};
static const initial vd={triangle},cd={address},ad={commands};
static u32 rgb[4][8],mip[2][4],empty[4][8];
static u8 red[4][8];
static const initial rgba={rgb,32},r8={red,8};
static const initial layers[]={{empty,32},{empty,16},{rgb,32},{mip,16}};
static object *device,*context,*vs,*ps,*vs_ia,*ps_raw,*ps_array,*ps_special,*inputs,*other,*none;
static object *result,*stage,*rtv,*image,*gray,*array,*view,*single,*layered,*vb,*ib,*args,*cb;

static u32 color(u32 x,u32 y) { return (13+11*x)|((23+41*y)<<8)|((31+x*13+7*y)<<16)|0xac000000; }
static u32 flip(u32 x) { return (x&0xff00ff00)|((x&255)<<16)|((x>>16)&255); }
static int verify(u32 pass,u32 alpha) {
    mapping m;
    SLOT(copy,context,47)(context,stage,result);
    if (SLOT(map_fn,context,14)(context,stage,0,1,0,&m) || !m.data || m.row<40) return 0;
    for (u32 y=0;y<6;++y) for (u32 x=0;x<10;++x) {
        const u32* row=(const u32*)((u8*)m.data+y*m.row);
        u32 expected=0;
        if (pass==1) {
            if (x<8 && y<4) expected=flip(color(x,y))&0xffffff;
            expected|=alpha<<24;
        } else if (pass==2) {
            expected=0xff000000;
            if (x<8 && y<4) expected|=(17+x+y*9)<<16;
        } else if (pass==3 && x<4 && y<2) expected=flip(color(x+4,y+2));
        else if (pass==4) expected=0xff0080ff;
        if (row[x]!=expected) return 0;
    }
    SLOT(unmap,context,15)(context,stage,0);
    return 1;
}

int entry(u32 test) {
    if (D3D11CreateDevice(0,1,0,0,0,0,7,&device,0,&context)) return 1;
    if (VS(generated,vs) || VS(mixed,vs_ia) || PSH(show_id,ps) || PSH(load2d,ps_raw) ||
        PSH(load_array,ps_array) || PSH(convert,ps_special)) return 2;
    generated.input.records[0].type=3; // SV_VertexID is UINT, not FLOAT
    if (!VS(generated,other) || other) return 3;
    generated.input.records[0].type=1;
    generated.words[5]=8; // declaration and system semantic must agree
    if (!VS(generated,other) || other) return 4;
    generated.words[5]=6;
    load2d.words[13]=7; // primitive ID != position
    if (!PSH(load2d,other) || other) return 5;
    load2d.words[13]=1;
    load2d.words[11]=0x101012; // the address also needs position.y
    if (!PSH(load2d,other) || other) return 21;
    load2d.words[11]=0x101032;
    if (LAYOUT(mixed,1,inputs) || !LAYOUT(mixed,2,other) || other ||
        !LAYOUT(generated,1,other) || other) return 6;
    for (u32 y=0;y<4;++y) for (u32 x=0;x<8;++x) {
        rgb[y][x]=color(x,y);
        red[y][x]=(u8)(17+x+9*y);
        if (x>=4 && y>=2) mip[y-2][x-4]=color(x,y);
    }
    if (BUFFER(i16,data16,ib) || BUFFER(vbuf,vd,vb) || BUFFER(arguments,ad,args) ||
        BUFFER(constants,cd,cb) || TEXTURE(target_desc,0,result) || TEXTURE(stage_desc,0,stage) ||
        TEXTURE(rgb_desc,&rgba,image) || TEXTURE(array_desc,layers,array) || TEXTURE(r8_desc,&r8,gray) ||
        SLOT(make,device,9)(device,result,0,&rtv) ||
        SRV(image,0,view) || SRV(gray,0,single) || SRV(array,0,layered)) return 7;
    SLOT(topology,context,24)(context,4);
    SLOT(set_viewport,context,44)(context,1,&port);
    SLOT(target,context,33)(context,1,&rtv,0);
    SLOT(ia,context,17)(context,0);
    SET_VS(test==1?vs_ia:vs);
    SET_PS(ps);
    if (test==3) {
        if (!mapped_constants_for_draw(device,context,16,0)) return 8;
    } else SLOT(set,context,16)(context,0,1,&cb);
    if (test==2) BIND(layered); else BIND(view);
    DRAW();
    if (test || !verify(1,64)) return 8;
    INST(3);
    if (!verify(1,191)) return 9;
    SLOT(index_buffer,context,19)(context,ib,57,2);
    SLOT(indexed,context,12)(context,3,1,3);
    if (!verify(1,64)) return 10;
    SLOT(indirect,context,40)(context,args,0);
    if (!verify(1,128)) return 11;
    SET_PS(ps_raw);
    BIND(single);
    DRAW();
    if (!verify(2,0)) return 12; // R8 missing alpha stays 1 outside the texture
    BIND(none);
    SLOT(clear,context,50)(context,rtv,sentinel);
    DRAW();
    if (!verify(0,0)) return 13; // unbound resource returns all zeros
    SET_PS(ps_array);
    BIND(layered);
    address[2]=address[3]=1;
    UPDATE();
    DRAW();
    if (!verify(3,0)) return 14;
    address[3]=2; // beyond the 2-level chain
    UPDATE();
    SLOT(clear,context,50)(context,rtv,sentinel);
    DRAW();
    if (!verify(0,0)) return 15;
    address[2]=2; address[3]=0; // third slice, out of range
    UPDATE();
    SLOT(clear,context,50)(context,rtv,sentinel);
    DRAW();
    if (!verify(0,0)) return 16;
    SET_PS(ps_special);
    DRAW();
    if (!verify(4,0)) return 17;
    u32 stride=16,offset=0;
    SLOT(ia,context,17)(context,inputs);
    SLOT(vertex_buffer,context,18)(context,0,1,&vb,&stride,&offset);
    SET_VS(vs_ia);
    SET_PS(ps);
    BIND(view);
    SLOT(instanced,context,21)(context,3,2,1,42);
    if (!verify(1,128)) return 18;
    SLOT(reset,context,110)(context);
    if (DROP(vs) || DROP(vs_ia) || DROP(ps) || DROP(ps_raw) || DROP(ps_array) ||
        DROP(ps_special) || DROP(inputs) || DROP(vb) || DROP(ib) || DROP(cb) || DROP(args) ||
        DROP(rtv) || DROP(stage) || DROP(result) || DROP(view) || DROP(single) || DROP(layered) ||
        DROP(image) || DROP(gray) || DROP(array) || DROP(context) || DROP(device)) return 19;
    return PRINT("DXBC procedural and mixed inputs verified 660 pixels\n") ? 0 : 20;
}
