// An owned, indexed ridge mesh. Project its two faces from opposite angles
// and light each face with a different normal. No runtime shader compiler.
#include "quad.h"
int _fltused;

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

// Four scalar writes to o0, each consuming ALL four post-swizzle components.
#define PROJECTION \
    0x0100086a, \
    0x04000059,0x208e46,0,4, \
    0x0300005f,0x1010f2,0, 0x0300005f,0x101072,1, \
    0x04000067,0x1020f2,0,1, 0x03000065,0x102072,1, \
    0x08000011,0x102012,0,0x101e46,0,0x208e46,0,0, \
    0x08000011,0x102022,0,0x101e46,0,0x208e46,0,1, \
    0x08000011,0x102042,0,0x101e46,0,0x208e46,0,2, \
    0x08000011,0x102082,0,0x101e46,0,0x208e46,0,3, \
    0x05000036,0x102072,1,0x101e46,1, \
    0x0100003e
static const shader_code transform={
    HEADER(COUNT(PROJECTION)),{2,8,{{56,0,0,3,0,0xf0f},{72,0,0,3,1,0x707}},"POSITION","NORMAL"},
    OUTPUT,{2,8,{{56,0,1,3,0,15},{72,0,0,3,1,0x807}},"SV_Position","NORMAL"},
    CODE(0x10040,PROJECTION)
};

// dp3, max and min clamp the light strength. mad_sat maps to RGB before
// subtracting a bias. dp2 writes TWO lanes with the same scalar result.
#define LIGHT \
    0x04000059,0x208e46,1,5, \
    0x03001062,0x101072,1, 0x03000065,0x1020f2,0, 0x02000068,2, \
    0x09000010,0x100012,0,0x101e46,1,0x80208e46,0x81,1,0, \
    0x07000034,0x100012,0,0x10000a,0,0x4001,0, \
    0x07000033,0x100012,0,0x10000a,0,0x4001,0x3f000000, \
    0x0c002032,0x100072,1,0x10000a,0,0x80208e46,0x81,1,1,0x208e46,1,2, \
    0x09000000,0x102072,0,0x100e46,1,0x8020802a,0x41,1,3, \
    0x0b00000f,0x1000a2,0,0x80208e46,0x41,1,3,0x80208e46,0xc1,1,4, \
    0x07000000,0x102082,0,0x10001a,0,0x10003a,0, \
    0x0100003e
static shader_code light={
    HEADER(COUNT(LIGHT)),{1,8,{{56,0,0,3,1,0x707}},"NORMAL"},
    OUTPUT,{1,8,{{56,0,64,3,0,15}},"SV_Target"},
    CODE(0x40,LIGHT)
};
_Static_assert(COUNT(LIGHT)==77,"negative case offsets");

// The first three lanes each have one NaN, including a signaling NaN.
// The fourth lane has two. Saturation must yield zero before the add.
// Flushing a denormal operand before multiplication matters to alpha.
#define SPECIAL \
    0x04000059,0x208e46,1,3, 0x03000065,0x1020f2,0, 0x02000068,2, \
    0x09000033,0x100032,0,0x208e46,1,0,0x208e46,1,1, \
    0x09000034,0x1000c2,0,0x208e46,1,0,0x208e46,1,1, \
    0x05002036,0x1000f2,0,0x100e46,0, \
    0x09000038,0x100082,1,0x20800a,1,2,0x20801a,1,2, \
    0x07000000,0x100082,0,0x10003a,0,0x10003a,1, \
    0x07000000,0x102082,0,0x10003a,0,0x4001,0x3e800000, \
    0x05000036,0x102072,0,0x100e46,0,0x0100003e
static const shader_code special={
    HEADER(COUNT(SPECIAL)),{0,8,{{0}},"",""},
    OUTPUT,{1,8,{{56,0,64,3,0,15}},"SV_Target"},
    CODE(0x40,SPECIAL)
};
static const u32 patterns[5][4]={
    {0x7fc01234,0x3e800000,0x7f800001,0x7fc00000},
    {0x3f400000,0xffc00001,0x3f400000,0xffc00002},
    {0x007fffff,0x7e800000}
};
static const element streams[]={{"position",0,2,0,0,0,0},{"normal",0,6,0,16,0,0}};
static const float ridge[][7]={
    {-1,1,.75f,1,.5f,0,1},{0,1,.25f,1,.5f,0,1},
    {-1,-1,.75f,1,.5f,0,1},{0,-1,.25f,1,.5f,0,1},
    {0,1,.25f,1,-.5f,0,1},{1,1,.75f,1,-.5f,0,1},
    {0,-1,.25f,1,-.5f,0,1},{1,-1,.75f,1,-.5f,0,1}
};
static const u16 order[]={0,1,2,2,1,3,4,5,6,6,5,7};
static const float matrices[][4][4]={
    {{.5f,0,.5f,-.125f},{0,.75f,0,0},{0,0,.5f,.25f},{0,0,0,1}},
    {{.5f,0,-.5f,.125f},{0,.75f,0,0},{0,0,.5f,.25f},{0,0,0,1}}
};
static const float material[][4]={
    {-1,.125f,-.25f,7},{4,-1.5f,0,1},{-.25f,.25f,.5f,1},
    {.5f,.5f,.25f,1},{-.5f,-.5f,.5f,1}
};
static const buffer mesh_desc={sizeof(ridge),1,1},indices_desc={sizeof(order),1,2};
static const buffer matrix_desc={sizeof(matrices[0]),0,4},material_desc={sizeof(material),0,4};
static const initial mesh_data={ridge},indices_data={order},material_data={material};
static const texture target_desc={32,24,1,1,28,1,0,0,0x20};
static const texture stage_desc={32,24,1,1,28,1,0,3,0,0x20000};
static const viewport port={0,0,32,24,0,1};
static const float clear_color[]={0,0,0,1};
static object *device,*context,*vb,*ib,*vs,*ps,*edge,*layout_obj,*matrix,*params,*rt,*stage,*rtv;

static int rejected(u32* word,u32 replacement) {
    u32 saved=*word;
    *word=replacement;
    object* out=(object*)1;
    u32 code=SLOT(shader,device,15)(device,&light.magic,light.size,0,&out);
    *word=saved;
    return code==0x80070057 && !out;
}

static int verify(u32 frame) {
    SLOT(copy,context,47)(context,stage,rt);
    mapping mapped;
    if (SLOT(map_fn,context,14)(context,stage,0,1,0,&mapped) || !mapped.data || mapped.row<128) return 0;
    for (u32 y=0;y<24;++y) {
        const u32* row=(const u32*)((u8*)mapped.data+y*mapped.row);
        for (u32 x=0;x<32;++x) {
            // The projected ridge is fixed at x=16. Its left and right
            // extents are 4 and 12 pixels, reversed on the second view.
            u32 expected=0xff000000;
            if (y>=3 && y<21 && x>=(frame ? 4u : 12u) && x<(frame ? 20u : 28u)) {
                // N dot L = 3/4 or -1/4 -> 1/2 or 0. After saturation
                // and bias, RGB = (3/4,3/4,1/4) or (0,0,1/4).
                expected=frame==2 ? 0x40bf40bf : x<16 ? 0xff40bfbf : 0xff400000;
            }
            if (row[x]!=expected) return 0;
        }
    }
    SLOT(unmap,context,15)(context,stage,0);
    return 1;
}

int entry(u32 test) {
    if (D3D11CreateDevice(0,1,0,0,0,0,7,&device,0,&context)) return 1;
    if (SLOT(shader,device,12)(device,&transform.magic,transform.size,0,&vs)) return 2;
    if (test==1) {
        light.input.records[0].mask=0xf0f;
        light.words[7]=0x1010f2;
    }
    if (SLOT(shader,device,15)(device,&light.magic,light.size,0,&ps) ||
        SLOT(shader,device,15)(device,&special.magic,special.size,0,&edge)) return 3;
    if (!test) {
        // A signature cannot read an undeclared lane or mark a lane
        // never-written while the shader writes that lane unconditionally.
        if (!rejected(&light.input.records[0].mask,0xf07) ||
            !rejected(&light.output.records[0].mask,0x10f)) return 13;
        if (!rejected(&light.input.records[0].mask,0) || !rejected(light.words+7,0x101032) ||
            !rejected(light.words+14,0x090007ff) || !rejected(light.words+15,0x100002) ||
            !rejected(light.words+17,0x101ff6)) return 4; // undeclared input.w
        if (!rejected(light.words+20,0x101) || !rejected(light.words+20,0x80000081) ||
            !rejected(light.words+26,0x10001a) || !rejected(light.words+68,5) ||
            !rejected(light.words+70,0x102042)) return 5; // incomplete output.w
    }
    if (SLOT(make_layout,device,11)(device,streams,2,&transform.magic,transform.size,&layout_obj) ||
        BUFFER(mesh_desc,mesh_data,vb) || BUFFER(indices_desc,indices_data,ib) ||
        BUFFER(material_desc,material_data,params) || SLOT(make,device,3)(device,&matrix_desc,0,&matrix) ||
        TEXTURE(target_desc,0,rt) || TEXTURE(stage_desc,0,stage) ||
        SLOT(make,device,9)(device,rt,0,&rtv)) return 6;
    u32 stride=28,offset=0;
    SLOT(ia,context,17)(context,layout_obj);
    SLOT(vertex_buffer,context,18)(context,0,1,&vb,&stride,&offset);
    SLOT(index_buffer,context,19)(context,ib,57,0);
    SLOT(topology,context,24)(context,4);
    SLOT(bind,context,11)(context,vs,0,0);
    SLOT(bind,context,9)(context,ps,0,0);
    if (test==3) {
        if (!mapped_constants_for_draw(device,context,7,0)) return 7;
    } else SLOT(set,context,7)(context,0,1,&matrix);
    if (test==2) {
        if (!mapped_constants_for_draw(device,context,16,1)) return 7;
    } else SLOT(set,context,16)(context,1,1,&params);
    SLOT(set_viewport,context,44)(context,1,&port);
    SLOT(target,context,33)(context,1,&rtv,0);
    if (test) {
        SLOT(indexed,context,12)(context,12,0,0);
        return 7;
    }
    for (u32 frame=0;frame<3;++frame) {
        if (frame<2) SLOT(update,context,48)(context,matrix,0,0,matrices[frame],0,0);
        else {
            SLOT(update,context,48)(context,params,0,0,patterns,0,0);
            SLOT(bind,context,9)(context,edge,0,0);
        }
        SLOT(clear,context,50)(context,rtv,clear_color);
        SLOT(indexed,context,12)(context,12,0,0);
        if (!verify(frame)) return 8+frame;
    }
    SLOT(reset,context,110)(context);
    if (DROP(vb) || DROP(ib) || DROP(matrix) || DROP(params) || DROP(layout_obj) ||
        DROP(vs) || DROP(ps) || DROP(edge) || DROP(rtv) || DROP(rt) || DROP(stage) ||
        DROP(context) || DROP(device)) return 11;
    return PRINT("DXBC lighting verified 2304 pixels\n") ? 0 : 12;
}
