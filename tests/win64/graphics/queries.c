// Occlusion and predication against a counted, single-sample depth buffer.
// The visible sample counts are areas of integer rectangles.
#include "quad.h"
int _fltused;

typedef struct { u32 kind,flags; } query_desc;
typedef struct { int l,t,r,b; } rect;
typedef struct { u32 fill,cull,ccw; int bias; float clamp,slope; u32 clip,scissor,multi,aa; } raster_state;
typedef struct { u32 a; u16 b,c; u8 rest[8]; } iid;
typedef u32 (*query_interface)(object*,const iid*,object**);
typedef u32 (*make_state)(object*,const void*,object**);
typedef u32 (*query_data)(object*,object*,void*,u32,u32);
typedef void (*predication)(object*,object*,u32);
typedef void (*get_predication)(object*,object**,u32*);
typedef void (*get_owner)(object*,object**);
typedef void (*set_scissor)(object*,u32,const rect*);
typedef void (*clear_z)(object*,object*,u32,float,u8);
typedef void (*set_blend)(object*,object*,const float*,u32);
typedef u32 (*check_format)(object*,u32,u32*);
typedef u32 (*check_quality)(object*,u32,u32,u32*);
typedef u32 (*check_feature)(object*,u32,void*,u32);
#define STATE(slot,desc,out) SLOT(make_state,device,slot)(device,&desc,&out)
#define QUERY(desc,out) STATE(24,desc,out)
#define PREDICATE(desc,out) STATE(25,desc,out)
#define BEGIN(q) SLOT(ia,context,27)(context,q)
#define END(q) SLOT(ia,context,28)(context,q)
#define DATA(q,p,n,f) SLOT(query_data,context,29)(context,q,p,n,f)
#define SET(q,b) SLOT(predication,context,30)(context,q,b)
#define GET(q,b) SLOT(get_predication,context,86)(context,q,b)
#define DRAW(n) SLOT(indexed,context,12)(context,6,1,(n)*4)
#define COPY() SLOT(copy,context,47)(context,stage,rt)
#define CLEAR(c) SLOT(clear,context,50)(context,rtv,c)
#define CLEAR_Z(z) SLOT(clear_z,context,53)(context,dsv,1,z,0)
#define MASK(bits) SLOT(set_blend,context,35)(context,0,0,bits)

static const iid async_id={0x4b35d0cd,0x1e15,0x4258,{0x9c,0x98,0x1b,0x13,0x33,0xf6,0xdd,0x3b}};
static const iid query_id={0xd6c00747,0x87b7,0x425e,{0xb8,0x4d,0x44,0xd1,8,0x56,0x0a,0xfd}};
static const iid predicate_id={0x9eb576dd,0x9f77,0x4d86,{0x81,0xaa,0x8b,0xab,0x5f,0xe4,0x90,0xe2}};
static const query_desc event_desc={0},samples={1},binary={5},hint={5,1};
static const query_desc bad_flags={1,1},timestamp={2},invalid_desc={~0u};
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
    QUAD(.75f,1,0,0), QUAD(.875f,1,0,1), QUAD(.25f,0,1,0),
    QUAD(.5f,0,0,1), QUAD(.125f,1,1,0)
};
static const buffer mesh_desc={sizeof(surfaces),1,1};
static const initial mesh_data={surfaces};
static const texture target_desc={24,16,1,1,28,1,0,0,0x20};
static const texture stage_desc={24,16,1,1,28,1,0,3,0,0x20000};
static const texture depth_desc={24,16,1,1,40,1,0,0,0x40};
static const viewport port={0,0,24,16,0,1};
static const rect middle={4,2,20,10},outside={28,18,30,20};
static const raster_state clipped={3,3,0,0,0,0,1,1};
static const float black[]={0,0,0,1},white[]={1,1,1,1};
static object *device,*context,*vb,*ib,*layout_obj,*vs,*ps,*rt,*rtv,*image,*dsv,*stage,*scissor;
static object *event_q,*outer,*inner,*yes,*no,*hint_q,*other;

static int identity(object* obj,const iid* id) {
    object* result;
    return !SLOT(query_interface,obj,0)(obj,id,&result) && result==obj && DROP(result);
}

static int capabilities(void) {
    check_format format=SLOT(check_format,device,29);
    check_quality quality=SLOT(check_quality,device,30);
    check_feature feature=SLOT(check_feature,device,33);
    u32 flags=0,n=99,pair[2]={28,~0u};
    // Texture2D, loads, sampling, mips, autogen, RTV, blending and
    // typed UAV stores. No 3D, comparison sampling, MSAA, UAV loads or gather.
    if (format(device,28,&flags) || (flags&0x200f320)!=0x200f320 || !(flags&2) ||
        (flags&0xe00440) || feature(device,2,pair,8) || pair[1]!=flags) return 0;
    if (feature(device,3,pair,8) || pair[1]!=0x80 ||
        format(device,87,&flags) || (flags&0xf220)!=0xf220 || (flags&2) ||
        format(device,40,&flags) || flags!=0x110020 ||
        format(device,57,&flags) || !(flags&4) || (flags&2) ||
        // BC1 views are sampleable. Their typeless parent only exposes
        // storage and casting. BC6H remains unsupported by this profile.
        format(device,71,&flags) || flags!=0x1213a0 ||
        format(device,70,&flags) || flags!=0x1210a0 ||
        format(device,94,&flags) || flags || !format(device,0,&flags) ||
        !format(device,~0u,&flags) || !format(device,28,0)) return 0;
    if (quality(device,28,1,&n) || n!=1 || quality(device,28,4,&n) || n ||
        quality(device,40,1,&n) || n!=1 || !quality(device,28,0,&n)) return 0;
    if (feature(device,0,pair,8) || pair[0] || pair[1] ||
        feature(device,1,&n,4) || n || feature(device,4,&n,4) || n ||
        !feature(device,2,pair,4) ||
        !feature(device,~0u,pair,8)) return 0;
    return 1;
}

static int pixels(u32 background) {
    mapping m;
    COPY();
    if (SLOT(map_fn,context,14)(context,stage,0,1,0,&m) || !m.data || m.row<96) return 0;
    for (u32 y=0;y<16;++y) {
        const u32* row=(const u32*)((u8*)m.data+y*m.row);
        for (u32 x=0;x<24;++x)
            if (row[x]!=(x>=4 && x<20 && y>=2 && y<10 ? 0xff00ff00 : background)) return 0;
    }
    SLOT(unmap,context,15)(context,stage,0);
    return 1;
}

int entry(u32 test) {
    if (D3D11CreateDevice(0,1,0,0,0,0,7,&device,0,&context)) return 1;
    if (QUERY(event_desc,event_q) || QUERY(samples,outer) || QUERY(samples,inner) ||
        PREDICATE(binary,yes) || PREDICATE(binary,no) || PREDICATE(hint,hint_q)) return 2;
    if (SLOT(make_state,device,24)(device,&samples,0)!=1 ||
        !QUERY(bad_flags,other) || other || !PREDICATE(samples,other) || other ||
        !QUERY(invalid_desc,other) || other || QUERY(timestamp,other)!=0x887a0004 || other) return 3;
    if (SLOT(count,outer,7)(outer)!=8 || SLOT(count,event_q,7)(event_q)!=4 ||
        SLOT(count,yes,7)(yes)!=4 || !identity(outer,&async_id) || !identity(yes,&query_id) ||
        !identity(yes,&predicate_id) || SLOT(query_interface,outer,0)(outer,&predicate_id,&other)!=0x80004002 ||
        other) return 4;
    query_desc desc;
    SLOT(describe,hint_q,8)(hint_q,&desc);
    SLOT(get_owner,hint_q,3)(hint_q,&other);
    if (desc.kind!=5 || desc.flags!=1 || other!=device || !DROP(other)) return 5;
    if (!capabilities()) return 6;
    if (test==1) BEGIN(event_q);
    if (test==2) { BEGIN(yes); SET(yes,0); }
    if (test==3) { END(yes); SET(yes,0); BEGIN(yes); }
    if (test==4) SET(outer,1);
    if (test) return 7;
    u32 flag=99;
    GET(&other,&flag);
    if (other || flag || DATA(event_q,0,0,1)) return 8;
    END(event_q);
    if (DATA(event_q,&flag,4,0) || flag!=1 || !DATA(event_q,&flag,8,0) ||
        !DATA(event_q,0,4,0) || !DATA(event_q,&flag,4,2) || !DATA(hint_q,&flag,4,0)) return 9;
    if (QUERY(samples,other)) return 10;
    BEGIN(other);
    if (DROP(other)) return 11; // abandon a live query
    if (TEXTURE(target_desc,0,rt) || TEXTURE(stage_desc,0,stage) || TEXTURE(depth_desc,0,image) ||
        SLOT(make,device,9)(device,rt,0,&rtv) || SLOT(make,device,10)(device,image,0,&dsv) ||
        BUFFER(mesh_desc,mesh_data,vb) || BUFFER(i16,data16,ib) || STATE(22,clipped,scissor)) return 12;
    if (SLOT(shader,device,12)(device,&vertex.magic,vertex.size,0,&vs) ||
        SLOT(shader,device,15)(device,&paint.magic,paint.size,0,&ps) ||
        SLOT(make_layout,device,11)(device,layout,2,&vertex.magic,vertex.size,&layout_obj)) return 13;
    u32 stride=32,offset=0;
    SLOT(ia,context,17)(context,layout_obj);
    SLOT(vertex_buffer,context,18)(context,0,1,&vb,&stride,&offset);
    SLOT(index_buffer,context,19)(context,ib,57,2);
    SLOT(topology,context,24)(context,4);
    SLOT(bind,context,11)(context,vs,0,0);
    SLOT(bind,context,9)(context,ps,0,0);
    SLOT(set_viewport,context,44)(context,1,&port);
    SLOT(target,context,33)(context,1,&rtv,dsv);
    CLEAR(black); CLEAR_Z(1.f);

    u64 total=~(u64)0;
    BEGIN(outer); BEGIN(yes); DRAW(0); END(yes);  // 384
    if (DATA(yes,&flag,4,1) || flag!=1 || DATA(outer,&total,8,0)!=1 || total!=~(u64)0) return 14;
    SET(yes,1); // equality suppresses draws, clears and copies
    GET(&other,&flag);
    if (other!=yes || !flag || !DROP(other)) return 15;
    DRAW(4); CLEAR(white); CLEAR_Z(.125f); COPY();
    SLOT(ia,context,43)(context,scissor);
    SLOT(set_scissor,context,45)(context,1,&middle); // state changes still take effect
    SET(0,1);
    GET(&other,&flag);
    if (other || !flag) return 16;
    BEGIN(inner); BEGIN(no); DRAW(1); END(no); // behind the red layer
    if (DATA(no,&flag,4,1) || flag) return 17;
    SET(no,1); DRAW(2); // 16 * 8 green samples pass
    SET(no,0); DRAW(4); CLEAR(white);
    SET(0,0); END(outer); END(inner);
    if (DATA(inner,&total,8,1) || total!=128 || DATA(outer,&total,8,0) || total!=512) return 18;
    if (!pixels(0xff0000ff)) return 19;
    BEGIN(outer); BEGIN(hint_q);
    SLOT(set_scissor,context,45)(context,1,&outside);
    DRAW(4); // no coverage
    SLOT(ia,context,43)(context,0);
    MASK(0); DRAW(4); MASK(~0u); // no color or depth writes
    END(hint_q);
    SET(hint_q,0); CLEAR(white); SET(0,0);
    END(outer);
    if (DATA(outer,&total,8,1) || total) return 20;
    BEGIN(outer); BEGIN(inner); DRAW(3); END(inner); // 384 - 128 = 256
    if (DATA(inner,&total,8,0) || total!=256 || !pixels(0xffff0000)) return 21;
    BEGIN(outer); DRAW(4); END(outer); // a new Begin resets the partial count
    if (DATA(outer,&total,8,0) || total!=384) return 22;
    END(outer); // an empty bracket
    if (DATA(outer,&total,8,0) || total) return 23;
    SET(yes,1);
    if (!DROP(yes)) return 24;
    SLOT(reset,context,110)(context);
    GET(&other,&flag);
    if (other || flag || DROP(vb) || DROP(ib) || DROP(layout_obj) || DROP(vs) || DROP(ps) ||
        DROP(rtv) || DROP(rt) || DROP(stage) || DROP(image)!=1 || DROP(dsv) || DROP(scissor) ||
        DROP(outer) || DROP(inner) || DROP(no) || DROP(event_q) || DROP(hint_q) ||
        DROP(context) || DROP(device)) return 25;
    return PRINT("D3D11 queries verified 512,128,0,256,384 samples and 768 pixels\n") ? 0 : 26;
}
