// Independent depth, culling and half-open rectangle oracle. All geometry
// consists of screen-covering clockwise pairs. Depth and color are constant
// within each pair so interpolation never changes a comparison.
#include "quad.h"
int _fltused;

typedef struct { int l,t,r,b; } rect;
typedef struct { u32 format,type,flags,mip,first,count; } depth_view;
typedef struct {
    u32 enable,write,compare,stencil;
    u8 read_mask,write_mask,pad[2];
    u32 front[4],back[4];
} depth_state;
typedef struct {
    u32 fill,cull,ccw;
    int bias;
    float clamp,slope;
    u32 clip,scissor,multi,aa;
} raster_state;
_Static_assert(sizeof(depth_state)==52 && sizeof(raster_state)==40 && sizeof(depth_view)==24,"state ABI");
typedef u32 (*make_state)(object*,const void*,object**);
typedef void (*set_depth)(object*,object*,u32);
typedef void (*set_scissor)(object*,u32,const rect*);
typedef void (*clear_z)(object*,object*,u32,float,u8);
typedef void (*get_state)(object*,object**);
typedef void (*get_target)(object*,u32,object**,object**);
typedef void (*get_depth)(object*,object**,u32*);
typedef void (*get_scissor)(object*,u32*,rect*);
#define STATE(slot,desc,out) SLOT(make_state,device,slot)(device,&desc,&out)
#define DEPTH(d) SLOT(set_depth,context,36)(context,d,37)
#define RASTER(r) SLOT(ia,context,43)(context,r)
#define BOX(n,p) SLOT(set_scissor,context,45)(context,n,p)
#define TARGET(d) SLOT(target,context,33)(context,1,&rtv,d)
#define DRAW(n) SLOT(indexed,context,12)(context,6,1,(n)*4)
#define SIZE_X 48
#define SIZE_Y 32

static const program paint={
    HEADER(14),{1,8,{{56,0,0,3,1,0xf0f}},"TEXCOORD"},
    OUTPUT,{1,8,{{56,0,64,3,0,15}},"SV_Target"},
    0x52444853,56,{
        0x40,14,0x03001062,0x1010f2,1,0x03000065,0x1020f2,0,
        0x05000036,0x1020f2,0,0x101e46,1,0x0100003e
    }
};
#define QUAD(z,r,g,b) {-1,1,z,1,r,g,b,1},{1,1,z,1,r,g,b,1},{-1,-1,z,1,r,g,b,1},{1,-1,z,1,r,g,b,1}
static const float surfaces[][8]={
    QUAD(.9375f,1,1,1),  // 0, behind the initial clear
    QUAD(.75f,1,0,0),    // 1, red
    QUAD(.25f,0,1,0),    // 2, green
    QUAD(.5f,0,0,1),     // 3, blue
    QUAD(.125f,1,1,0),   // 4, yellow
    QUAD(.375f,0,1,1),   // 5, cyan
    QUAD(.5f,1,0,1),     // 6, magenta
    QUAD(0,1,1,1),       // 7, rejected by winding or empty scissor only
    QUAD(.875f,0,0,1),   // 8, depth disabled
    QUAD(.875f,1,0,1)    // 9, DSV removed
};
static const buffer vbuffer={sizeof(surfaces),1,1};
static const initial surf={surfaces};
static const texture target_desc={SIZE_X,SIZE_Y,1,1,28,1,0,0,0x20};
static const texture stage_desc={SIZE_X,SIZE_Y,1,1,28,1,0,3,0,0x20000};
static const texture z_desc={SIZE_X,SIZE_Y,1,1,40,1,0,0,0x40};
static const texture small_desc={8,8,1,1,40,1,0,0,0x40};
static const texture malformed={SIZE_X,SIZE_Y,1,1,40,1,0,0,0x20};
static const depth_view dsv_desc={40,3,0,0},bad_view={40,3,0,1};
static const depth_state readonly={1,0,2},equal={1,1,3},off={0,0,8};
static const depth_state invalid_z={1,1,9},stencil={1,1,2,1};
static const raster_state clipped={3,3,0,0,0,0,1,1},two_sided={3,1,1,0,0,0,1,1};
static const raster_state reverse={3,3,1,0,0,0,1},cull_front={3,2,0,0,0,0,1};
static const raster_state invalid_rs={3,4,0,0,0,0,1};
static const viewport port={0,0,SIZE_X,SIZE_Y,0,1};
static const float black[]={0,0,0,1};
static const rect green={6,4,30,24},blue={16,12,44,40},yellow={-8,0,12,32};
static const rect cyan={0,8,12,32},magenta={34,0,48,22},corner={40,25,48,32};
static const rect no_depth={14,1,18,6},outside={60,42,80,56},inverted={10,0,3,4};
static object *device,*context,*vb,*ib,*layout_obj,*vs,*ps,*rt,*rtv,*image,*dsv,*stage;
static object *ro,*eq,*disabled,*scissor,*both,*ccw,*front,*other,*other2;

static u32 expected(u32 x,u32 y) {
    // Precomputed visible regions. In the yellow strip the earlier green
    // layer still blocks cyan, even though yellow itself did not write Z.
    if (x>=40 && y>=25) return 0xffff0000;
    if (x>=14 && x<18 && y>=1 && y<6) return 0xffff00ff;
    if (x<12) {
        if (y<8 || (x>=6 && y<24)) return 0xff00ffff;
        return 0xffffff00;
    }
    if (x<30 && y>=4 && y<24) return 0xff00ff00;
    if (x>=16 && x<44 && y>=12)
        return x>=34 && y<22 ? 0xffff00ff : 0xffff0000;
    return 0xff0000ff;
}

static int verify(u32 final) {
    SLOT(copy,context,47)(context,stage,rt);
    mapping m;
    if (SLOT(map_fn,context,14)(context,stage,0,1,0,&m)) return 0;
    for (u32 y=0;y<SIZE_Y;++y) {
        const u32* row=(const u32*)((u8*)m.data+y*m.row);
        for (u32 x=0;x<SIZE_X;++x)
            if (row[x]!=(final?expected(x,y):0xff000000)) return 0;
    }
    SLOT(unmap,context,15)(context,stage,0);
    return 1;
}

int entry(u32 test) {
    if (D3D11CreateDevice(0,1,0,0,0,0,7,&device,0,&context)) return 1;
    if (!TEXTURE(malformed,0,other) || other) return 2;
    if (TEXTURE(z_desc,0,image) || TEXTURE(target_desc,0,rt) || TEXTURE(stage_desc,0,stage)) return 3;
    make make_view=SLOT(make,device,10);
    if (!make_view(device,rt,0,&other) || other || !make_view(device,image,&bad_view,&other) || other) return 4;
    if (make_view(device,image,&dsv_desc,&dsv) || SLOT(make,device,9)(device,rt,0,&rtv)) return 5;
    depth_view dv;
    SLOT(describe,dsv,8)(dsv,&dv);
    SLOT(get_state,dsv,7)(dsv,&other);
    if (dv.format!=40 || dv.type!=3 || dv.flags || dv.mip || other!=image || !DROP(other)) return 6;
    if (!STATE(21,invalid_z,other) || other || !STATE(21,stencil,other) || other ||
        !STATE(22,invalid_rs,other) || other) return 7;
    if (STATE(21,readonly,ro) || STATE(21,equal,eq) || STATE(21,off,disabled) ||
        STATE(22,clipped,scissor) || STATE(22,two_sided,both) || STATE(22,reverse,ccw) ||
        STATE(22,cull_front,front)) return 8;
    if (STATE(21,readonly,other) || other!=ro || !DROP(other) ||
        STATE(22,clipped,other) || other!=scissor || !DROP(other)) return 9;
    depth_state dz;
    raster_state dr;
    SLOT(describe,ro,7)(ro,&dz);
    SLOT(describe,ccw,7)(ccw,&dr);
    if (!dz.enable || dz.write || dz.compare!=2 || dz.stencil || dr.fill!=3 ||
        dr.cull!=3 || !dr.ccw || !dr.clip || dr.scissor) return 9;
    if (BUFFER(vbuffer,surf,vb) || BUFFER(i16,data16,ib) ||
        SLOT(shader,device,12)(device,&vertex.magic,vertex.size,0,&vs) ||
        SLOT(shader,device,15)(device,&paint.magic,paint.size,0,&ps) ||
        SLOT(make_layout,device,11)(device,layout,2,&vertex.magic,vertex.size,&layout_obj)) return 10;
    u32 stride=32,offset=0;
    SLOT(ia,context,17)(context,layout_obj);
    SLOT(vertex_buffer,context,18)(context,0,1,&vb,&stride,&offset);
    SLOT(index_buffer,context,19)(context,ib,57,2);
    SLOT(topology,context,24)(context,4);
    SLOT(bind,context,11)(context,vs,0,0);
    SLOT(bind,context,9)(context,ps,0,0);
    SLOT(set_viewport,context,44)(context,1,&port);
    if (test==1) {
        if (TEXTURE(small_desc,0,other) || make_view(device,other,0,&other2)) return 11;
        TARGET(other2);
    }
    if (test==2) SLOT(clear_z,context,53)(context,dsv,2,1.f,1);
    if (test==3) BOX(2,&green);
    if (test==4) BOX(1,&inverted);
    if (test==5) DRAW(0); // no color target
    if (test) return 12;
    TARGET(dsv);
    SLOT(get_target,context,89)(context,1,&other,&other2);
    if (other!=rtv || other2!=dsv || !DROP(other) || !DROP(other2)) return 13;
    RASTER(scissor);
    BOX(1,&green);
    rect got;
    u32 n=0;
    SLOT(get_scissor,context,96)(context,&n,0);
    if (n!=1) return 14;
    SLOT(get_scissor,context,96)(context,&n,&got);
    if (n!=1 || got.l!=6 || got.t!=4 || got.r!=30 || got.b!=24) return 15;
    SLOT(get_state,context,94)(context,&other);
    if (other!=scissor || !DROP(other)) return 16;
    // Clears cover the full view regardless of the active scissor.
    SLOT(clear,context,50)(context,rtv,black);
    SLOT(clear_z,context,53)(context,dsv,1,.875f,0);
    RASTER(0);
    DRAW(0);
    if (!verify(0)) return 17;
    DRAW(1);
    RASTER(scissor);
    DRAW(2);
    BOX(1,&blue); DRAW(3);
    DEPTH(ro);
    SLOT(get_depth,context,92)(context,&other,&n);
    if (n!=37 || other!=ro || !DROP(other)) return 18;
    BOX(1,&yellow); DRAW(4);
    DEPTH(0);
    BOX(1,&cyan); DRAW(5);
    DEPTH(eq);
    BOX(1,&magenta); DRAW(6);
    DEPTH(0);
    RASTER(ccw); DRAW(7);
    RASTER(front); DRAW(7);
    RASTER(scissor); BOX(0,0); DRAW(7);
    BOX(1,&outside); DRAW(7);
    DEPTH(disabled);
    RASTER(both); BOX(1,&corner); DRAW(8);
    DEPTH(0);
    TARGET(0); BOX(1,&no_depth); DRAW(9);
    if (!verify(1)) return 19;
    SLOT(reset,context,110)(context);
    SLOT(get_target,context,89)(context,1,&other,&other2);
    if (other || other2) return 20;
    SLOT(get_depth,context,92)(context,&other,&n);
    if (other || n) return 21;
    SLOT(get_state,context,94)(context,&other);
    if (other) return 22;
    if (DROP(vb) || DROP(ib) || DROP(vs) || DROP(ps) || DROP(layout_obj) || DROP(ro) || DROP(eq) ||
        DROP(disabled) || DROP(scissor) || DROP(both) || DROP(ccw) || DROP(front) ||
        DROP(dsv) || DROP(image) || DROP(rtv) || DROP(rt) || DROP(stage) ||
        DROP(context) || DROP(device)) return 23;
    return PRINT("D3D11 depth and raster verified 3072 pixels\n") ? 0 : 24;
}
