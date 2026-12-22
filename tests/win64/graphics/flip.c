// Windows DXGI 1.2 flip model with a hidden HWND. Dirty regions override
// scrolled pixels. Only the logical guest DC is read back.
#include "quad.h"
int _fltused;

typedef struct { u32 first; u16 second,third; u8 rest[8]; } iid;
typedef struct { u32 width,height,format,stereo,samples,quality,usage,buffers,scale,effect,alpha,flags; } desc1;
typedef struct { u32 num,den,scanline,scale,windowed; } fullscreen;
typedef struct { int l,t,r,b; } rect;
typedef struct { int x,y; } point;
typedef struct { u32 count; const rect* dirty; const rect* scroll; const point* offset; } updates;
typedef struct { u32 x,y,z,r,b,end; } box;
_Static_assert(sizeof(desc1)==48 && sizeof(fullscreen)==20 && sizeof(updates)==32,"DXGI 1.2 descriptors");

IMPORT u32 CreateDXGIFactory2(u32,const iid*,object**);
IMPORT handle CreateWindowExW(u32,const u16*,const u16*,u32,int,int,int,int,handle,handle,handle,handle);
IMPORT int DestroyWindow(handle);
IMPORT int IsWindowVisible(handle);
IMPORT int SetWindowPos(handle,handle,int,int,int,int,u32);
IMPORT handle GetDC(handle);
IMPORT int ReleaseDC(handle,handle);
IMPORT u32 GetPixel(handle,int,int);
IMPORT u32 SetPixel(handle,int,int,u32);

typedef u32 (*query)(object*,const iid*,object**);
typedef u32 (*make_chain)(object*,object*,handle,const desc1*,const fullscreen*,object*,object**);
typedef u32 (*get_buffer)(object*,u32,const iid*,object**);
typedef u32 (*read_info)(object*,void*);
typedef u32 (*resize)(object*,u32,u32,u32,u32,u32);
typedef u32 (*present)(object*,u32,u32);
typedef u32 (*present1)(object*,u32,u32,const updates*);
typedef void (*get_target)(object*,u32,object**,object**);
typedef void (*update)(object*,object*,u32,const box*,const void*,u32,u32);

#define CREATE(full,obj) SLOT(make_chain,factory,15)(factory,device,hwnd,&desc,full,0,&obj)
#define BUFFER_AT(n,obj) SLOT(get_buffer,chain,9)(chain,n,&texture_id,&obj)
#define INFO(n,out) SLOT(read_info,chain,n)(chain,&out)
#define RESIZE(n,w,h,f) SLOT(resize,chain,13)(chain,n,w,h,f,0)
#define SHOW(flags) SLOT(present,chain,8)(chain,0,flags)
#define SHOW1(flags,data) SLOT(present1,chain,22)(chain,0,flags,data)
#define BIND(target_view) SLOT(target,context,33)(context,1,&target_view,0)
#define READ_TARGET() SLOT(get_target,context,89)(context,1,&other,0)
#define CLEAR(c) SLOT(clear,context,50)(context,view,c)
#define UPDATE(area,ptr) SLOT(update,context,48)(context,back,0,area,ptr,40,0)
#define INVALID_CALL 0x887a0001u

static const iid factory2_id={0x50c83a1c,0xe072,0x4c48,{0x87,0xb0,0x36,0x30,0xfa,0x36,0xa6,0xd0}};
static const iid chain1_id={0x790a45f7,0x0d42,0x4876,{0x98,0x3a,0x0a,0x55,0xcf,0xe6,0xf4,0xaa}};
static const iid texture_id={0x6f15aaf2,0xd208,0x4e89,{0x9a,0xb4,0x48,0x95,0x35,0xd3,0x4f,0x9c}};
static desc1 desc={0,0,28,0,1,0,0x20,2,0,3,3,0},observed;
static const fullscreen exclusive={60,1,1,0,0};
static const texture stage_desc={10,6,1,1,28,1,0,3,0,0x20000};
static const rect right={2,0,10,6},left={0,0,8,6},dirty[]={{0,0,2,6},{4,2,6,4},{8,0,10,6}};
static const rect beyond={0,0,11,6},negative={-1,0,6,6};
static const point east={2,0},west={-2,0};
static const updates all={0},advance={2,dirty,&right,&east},reverse={1,dirty+2,&left,&west};
static const updates invalid[]={{1,0},{1,&beyond},{2,dirty,&negative,&east},{1,dirty,&right,&west}};
static const float red[]={1,0,0,1},blue[]={0,0,1,1},magenta[]={1,0,1,1},orange[]={1,.5f,0,1};
static object *factory,*device,*context,*chain,*back,*second,*view,*stage,*other;
static handle hwnd,dc;
static u32 data[6][10],frames;

static u32 gradient(u32 x,u32 y) {
    return (5+x*19)|((21+y*23)<<8)|((11+x*7+y*13)<<16);
}

static int verify(u32 frame) {
    for (u32 y=0;y<(frame<6?6u:4u);++y) for (u32 x=0;x<(frame<6?10u:7u);++x) {
        u32 expected=0;
        switch (frame) {
        case 1: expected=0xff; break;
        case 2: expected=gradient(x,y); break;
        case 3: // previous frame shifts right two, with two newly painted regions
            expected=x<2 ? 0x00ffff : x>=4 && x<6 && y>=2 && y<4 ? 0x00ff00 : gradient(x-2,y);
            break;
        case 4: // shift the composed frame left, retaining the moving green patch
            expected=x>=8 ? 0xffff00 : x>=2 && x<4 && y>=2 && y<4 ? 0x00ff00 : gradient(x,y);
            break;
        case 5: expected=0xff0000; break;
        case 6: expected=0xff00ff; break;
        case 7: expected=0x0080ff; break;
        }
        if (GetPixel(dc,x,y)!=expected) return 0;
    }
    return 1;
}

// Check GPU backing stores independently of the composited front image.
static int old_red(object* image) {
    mapping mapped;
    SLOT(copy,context,47)(context,stage,image);
    if (SLOT(map_fn,context,14)(context,stage,0,1,0,&mapped) || !mapped.data || mapped.row<40) return 0;
    for (u32 y=0;y<6;++y) for (u32 x=0;x<10;++x)
        if (((u32*)((u8*)mapped.data+y*mapped.row))[x]!=0xff0000ff) return 0;
    SLOT(unmap,context,15)(context,stage,0);
    return 1;
}

static int acquire(void) {
    return !BUFFER_AT(0,back) && !SLOT(make,device,9)(device,back,0,&view);
}

int entry(void) {
    if (CreateDXGIFactory2(0,&factory2_id,&factory) || !factory) return 1;
    if (D3D11CreateDevice(0,1,0,0,0,0,7,&device,0,&context)) return 2;
    hwnd=CreateWindowExW(0,W("STATIC"),W("Flip"),0x80000000,0,0,10,6,0,0,GetModuleHandleW(0),0);
    if (!hwnd || IsWindowVisible(hwnd) || !(dc=GetDC(hwnd))) return 3;
    desc.buffers=1;
    if (!CREATE(0,other) || other) return 4;
    desc.buffers=2; desc.samples=4;
    if (!CREATE(0,other) || other) return 5;
    desc.samples=1;
    if (!CREATE(&exclusive,other) || other || CREATE(0,chain) ||
        !CREATE(0,other) || other) return 6; // one live flip chain per HWND
    fullscreen full;
    handle window;
    if (SLOT(query,chain,0)(chain,&chain1_id,&other) || other!=chain || !DROP(other) ||
        INFO(18,observed) || observed.width!=10 || observed.height!=6 || observed.buffers!=2 ||
        observed.alpha!=3 || observed.effect!=3 || INFO(19,full) || !full.windowed ||
        INFO(20,window) || window!=hwnd || SLOT(count,chain,23)(chain) ||
        INFO(24,other) || other) return 7;
    if (!acquire() || BUFFER_AT(1,second) || second==back || !BUFFER_AT(2,other) || other ||
        !SLOT(make,device,9)(device,second,0,&other) || other || TEXTURE(stage_desc,0,stage)) return 8;
    CLEAR(red);
    BIND(view);
    if (SetPixel(dc,1,2,0x123456)!=0x123456 || SHOW(1) || INFO(17,frames) || frames ||
        GetPixel(dc,1,2)!=0x123456) return 9;
    READ_TARGET();
    if (other!=view || !DROP(other) || SHOW1(0,&all) || !verify(1)) return 10;
    READ_TARGET();
    if (other || !old_red(second)) return 11;
    for (u32 y=0;y<6;++y) for (u32 x=0;x<10;++x) data[y][x]=gradient(x,y)|0xff000000;
    UPDATE(0,data);
    if (SHOW(0) || !verify(2) || BUFFER_AT(0,other) || other!=back || !DROP(other) ||
        !old_red(back)) return 12;
    for (u32 i=0;i<sizeof(invalid)/sizeof(*invalid);++i)
        if (SHOW1(0,invalid+i)!=INVALID_CALL) return 13;
    if (!SHOW1(0,0) || INFO(17,frames) || frames!=2) return 14;
    const box yellow={0,0,0,2,6,1},green={4,2,0,6,4,1},cyan={8,0,0,10,6,1};
    for (u32 y=0;y<6;++y) data[y][0]=data[y][1]=0xff00ffff;
    UPDATE(&yellow,data);
    for (u32 y=0;y<2;++y) data[y][0]=data[y][1]=0xff00ff00;
    UPDATE(&green,data);
    if (SHOW1(0,&advance) || !verify(3)) return 15;
    for (u32 y=0;y<6;++y) data[y][0]=data[y][1]=0xffffff00;
    UPDATE(&cyan,data);
    if (SHOW1(0,&reverse) || !verify(4)) return 16;
    BIND(view);
    CLEAR(blue);
    if (SHOW1(2,&all) || !verify(5)) return 17; // DO_NOT_SEQUENCE preserves binding
    READ_TARGET();
    if (other!=view || !DROP(other) || !RESIZE(0,7,4,87)) return 18;
    SLOT(reset,context,110)(context);
    if (DROP(view) || !DROP(back) || !RESIZE(0,7,4,87) || !DROP(second)) return 19;
    if (!ReleaseDC(hwnd,dc) || !SetWindowPos(hwnd,0,0,0,0,0,6) ||
        !SHOW(1) || !RESIZE(0,0,0,0) || INFO(17,frames) || frames!=5 ||
        INFO(18,observed) || observed.width!=10 || observed.height!=6) return 20;
    if (!SetWindowPos(hwnd,0,0,0,7,4,6) || !(dc=GetDC(hwnd)) ||
        !RESIZE(1,0,0,0) || !RESIZE(0,16384,16384,0) || RESIZE(0,0,0,87) ||
        INFO(18,observed) || observed.width!=7 || observed.height!=4 ||
        observed.format!=87 || observed.buffers!=2 || !acquire()) return 21;
    CLEAR(magenta);
    if (SHOW(0) || !verify(6) || INFO(17,frames) || frames!=6 ||
        DROP(view) || !DROP(back) || DROP(chain)) return 22;
    desc.effect=4;
    if (CREATE(0,chain) || !acquire()) return 23;
    CLEAR(orange);
    if (!SHOW1(0,&advance) || SHOW(0) || !verify(7) || INFO(17,frames) || frames!=1) return 24;
    if (IsWindowVisible(hwnd) || !ReleaseDC(hwnd,dc) || !DestroyWindow(hwnd) ||
        DROP(view) || !DROP(back) || DROP(chain) || DROP(stage) ||
        DROP(context) || DROP(device) || DROP(factory)) return 25;
    return PRINT("DXGI flip verified 7 frames and 476 pixels\n") ? 0 : 26;
}
