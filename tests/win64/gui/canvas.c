// Direct2D targets without a Direct3D device, checked through GetPixel,
// CopyPixels and the pixels of other targets: bitmaps, gradients, paths,
// strokes, layers, compatible targets, windows and WIC bitmaps.
#include "api.h"
int _fltused;

typedef struct { u32 a; u16 b,c; u8 d[8]; } guid;
typedef struct { float l,t,r,b; } box;
typedef struct { float x,y; } pair;
typedef struct { u32 x,y; } size;
typedef struct { float r,g,b,a; } color;
typedef struct { float m[6]; } matrix;
typedef struct { u32 type,format,alpha; float x,y; u32 usage,level; } properties;
typedef struct { u32 format,alpha; float x,y; } bitmap_properties;
typedef struct { handle window; size pixels; u32 present; } window_properties;
typedef struct { float at; color ink; } stop;
typedef struct { pair start,end; } line;
typedef struct { pair to,radius; float angle; u32 sweep,large; } arc;
typedef struct { box bounds; handle mask; u32 smooth; matrix by; float opacity; handle brush; u32 options; } layer;
typedef struct { u32 start,end,dash_cap,join; float miter; u32 dash; float offset; } style;
_Static_assert(sizeof(layer)==72 && sizeof(window_properties)==24 && sizeof(arc)==28,"Direct2D ABI sizes");

IMPORT u32 D2D1CreateFactory(u32,const guid*,const u32*,handle*);
IMPORT handle CreateWindowExW(u32,const u16*,const u16*,u32,int,int,int,int,handle,handle,handle,handle);
IMPORT int DestroyWindow(handle);
IMPORT handle GetDC(handle);
IMPORT int ReleaseDC(handle,handle);
IMPORT u32 GetPixel(handle,int,int);
IMPORT u32 CoInitializeEx(void*,u32);
IMPORT u32 CoCreateInstance(const guid*,handle,u32,const guid*,handle*);

static const guid factory_id={0x06152247,0x6f50,0x465a,{0x92,0x45,0x11,0x8b,0xfd,0x3b,0x60,0x07}};
static const guid wic_class={0xcacaf262,0x9370,0x4615,{0xa1,0x3b,0x9f,0x55,0x39,0xda,0x4c,0x0a}};
static const guid wic_id={0xec5ec8a9,0xc395,0x4314,{0x9c,0x77,0x54,0xd7,0xa9,0x35,0xff,0x70}};
static const guid pbgra={0x6fddc324,0x4e03,0x4bfe,{0xb1,0x85,0x3d,0x77,0x76,0x8d,0xc9,0x10}};

#define FN(result,obj,slot,...) ((result (*)(handle,__VA_ARGS__))(*(void***)(obj))[slot])
#define RELEASE(obj) ((u32 (*)(handle))(*(void***)(obj))[2])(obj)
#define BEGIN(t) ((void (*)(handle))(*(void***)(t))[48])(t)
#define END(t) FN(u32,t,49,u64*,u64*)(t,0,0)
#define CLEAR(t,c) FN(void,t,47,const color*)(t,c)
#define FILL(t,r,b) FN(void,t,17,const box*,handle)(t,r,b)
#define SOLID(t,c,out) FN(u32,t,8,const color*,const void*,handle*)(t,c,0,out)
#define PUT(t,bmp,to,alpha,from) FN(void,t,26,handle,const box*,float,u32,const box*)(t,bmp,to,alpha,0,from)

enum { SIDE=64 };
static const color white={1,1,1,1},red={1,0,0,1},blue={0,0,1,1},black={0,0,0,1};
static const properties usual;
static const bitmap_properties pixels32={87,1,96,96};
static const box all={0,0,SIDE,SIDE};
static u32 view[SIDE*SIDE];
static handle wic,store;

static int near(u32 got,u32 want) {
    for (int i=0;i<32;i+=8) {
        int d=(int)(got>>i&255)-(int)(want>>i&255);
        if (d>2 || d<-2) return 0;
    }
    return 1;
}
static int look(void) { return !FN(u32,store,7,const void*,u32,u32,void*)(store,0,SIDE*4,sizeof view,view); }
static int is(int x,int y,u32 want) { return near(view[y*SIDE+x],want); }

static int bitmaps(handle t) {
    // Two by two pixels of 0xAARRGGBB, one of them half transparent.
    static const u32 four[4]={0xffff0000,0xff00ff00,0xff0000ff,0x80000080};
    static const size two={2,2};
    static const box big={0,0,32,32},corner={32,0,64,32},one={1,0,2,1},small={0,32,8,40};
    handle b;
    if (FN(u32,t,4,size,const void*,u32,const void*,handle*)(t,two,four,8,&pixels32,&b)) return 1;
    BEGIN(t);
    CLEAR(t,&white);
    PUT(t,b,&big,1,0);
    PUT(t,b,&corner,.5f,&one);
    static const u32 dark[1]={0xff000000};
    static const u32 where[4]={0,0,1,1};
    if (FN(u32,b,10,const u32*,const void*,u32)(b,where,dark,4)) return 2;
    PUT(t,b,&small,1,0);
    if (END(t) || !look()) return 3;
    if (!is(4,4,0xffff0000) || !is(28,4,0xff00ff00) || !is(4,28,0xff0000ff) || !is(28,28,0xff7f7fff) ||
        !is(48,16,0xff80ff80) || !is(1,33,0xff000000) || !is(7,33,0xff00ff00) || !is(40,40,0xffffffff)) return 4;
    return RELEASE(b) ? 5 : 0;
}

static int gradients(handle t) {
    static const stop stops[2]={{0,{0,0,0,1}},{1,{1,1,1,1}}};
    static const line across={{0,0},{SIDE,0}};
    handle list,brush;
    if (FN(u32,t,9,const stop*,u32,u32,u32,handle*)(t,stops,2,0,0,&list) ||
        FN(u32,t,10,const line*,const void*,handle,handle*)(t,&across,0,list,&brush)) return 1;
    BEGIN(t);
    FILL(t,&all,brush);
    if (END(t) || !look()) return 2;
    for (int x=1;x<SIDE;++x) if ((view[x]&255)<(view[x-1]&255) || view[x]!=view[x+SIDE*50]) return 3;
    if ((view[0]&255)>4 || (view[SIDE-1]&255)<250 || !is(32,9,0xff828282)) return 4;
    return RELEASE(brush) || RELEASE(list) ? 5 : 0;
}

static int paths(handle factory,handle t) {
    // The lower half of a disc, by an arc, and a stroked line with a gap.
    handle path,sink,brush,dashes;
    if (FN(u32,factory,10,handle*)(factory,&path) || FN(u32,path,17,handle*)(path,&sink)) return 1;
    FN(void,sink,5,pair,u32)(sink,(pair){12,20},0);
    static const arc half={{52,20},{20,20},0,0,0};
    FN(void,sink,14,const arc*)(sink,&half);
    FN(void,sink,8,u32)(sink,1);
    if (((u32 (*)(handle))(*(void***)sink)[9])(sink)) return 2;
    RELEASE(sink);
    static const style plain={0,0,0,0,10,5,0};
    static const float lengths[2]={2,2};
    if (SOLID(t,&blue,&brush) || FN(u32,factory,11,const style*,const float*,u32,handle*)(factory,&plain,lengths,2,&dashes)) return 3;
    BEGIN(t);
    CLEAR(t,&white);
    FN(void,t,23,handle,handle,handle)(t,path,brush,0);
    FN(void,t,15,pair,pair,handle,float,handle)(t,(pair){0,50},(pair){64,50},brush,4,dashes);
    if (END(t) || !look()) return 4;
    if (!is(32,10,0xffffffff) || !is(32,30,0xff0000ff) || !is(32,38,0xff0000ff) || !is(32,42,0xffffffff) ||
        !is(15,37,0xffffffff) || !is(4,50,0xff0000ff) || !is(12,50,0xffffffff) || !is(20,50,0xff0000ff) ||
        !is(4,53,0xffffffff)) return 5;
    return RELEASE(dashes) || RELEASE(brush) || RELEASE(path) ? 6 : 0;
}

static int layers(handle factory,handle t) {
    // A disc cuts a square drawn at half opacity.
    static const struct { pair at; float x,y; } round={{32,32},16,16};
    handle disc,space,brush;
    if (FN(u32,factory,7,const void*,handle*)(factory,&round,&disc) ||
        FN(u32,t,13,const pair*,handle*)(t,0,&space) || SOLID(t,&red,&brush)) return 1;
    const layer cut={{-1e9f,-1e9f,1e9f,1e9f},disc,0,{{1,0,0,1,0,0}},.5f,0,0};
    BEGIN(t);
    CLEAR(t,&white);
    FN(void,t,40,const layer*,handle)(t,&cut,space);
    FILL(t,&all,brush);
    ((void (*)(handle))(*(void***)t)[41])(t);
    if (END(t) || !look()) return 2;
    if (!is(32,32,0xffff8080) || !is(18,18,0xffffffff) || !is(46,32,0xffff8080) || !is(50,32,0xffffffff)) return 3;
    BEGIN(t);
    FN(void,t,40,const layer*,handle)(t,&cut,space);
    if (END(t)!=0x88990016u) return 4; // D2DERR_PUSH_POP_UNBALANCED
    return RELEASE(brush) || RELEASE(space) || RELEASE(disc) ? 5 : 0;
}

static int offscreen(handle t) {
    static const pair half={32,32};
    static const box left={0,0,16,32},there={16,16,48,48};
    handle other,brush,image;
    if (FN(u32,t,12,const pair*,const size*,const void*,u32,handle*)(t,&half,0,0,0,&other)) return 1;
    if (SOLID(other,&red,&brush)) return 2;
    BEGIN(other);
    FILL(other,&left,brush);
    if (END(other) || FN(u32,other,57,handle*)(other,&image)) return 3;
    // Brushes and bitmaps work in the target this one came from.
    BEGIN(t);
    CLEAR(t,&white);
    PUT(t,image,&there,1,0);
    if (END(t) || !look()) return 4;
    if (!is(17,17,0xffff0000) || !is(30,46,0xffff0000) || !is(34,20,0xffffffff) || !is(8,20,0xffffffff)) return 5;
    RELEASE(brush);
    RELEASE(image);
    return RELEASE(other) ? 6 : 0;
}

static int windows(handle factory) {
    const handle w=CreateWindowExW(0,W("STATIC"),W(""),0x80000000u,0,0,SIDE,SIDE,0,0,0,0);
    const window_properties to={w,{SIDE,SIDE},0};
    static const box part={8,8,24,24};
    handle t,brush;
    size got;
    if (!w || FN(u32,factory,14,const void*,const void*,handle*)(factory,&usual,&to,&t) || SOLID(t,&red,&brush)) return 1;
    if (((handle (*)(handle))(*(void***)t)[59])(t)!=w) return 2;
    BEGIN(t);
    CLEAR(t,&black);
    FILL(t,&part,brush);
    if (END(t)) return 3;
    const handle dc=GetDC(w);
    if (GetPixel(dc,2,2)!=0 || GetPixel(dc,10,10)!=0xff || GetPixel(dc,30,10)!=0) return 4;
    ReleaseDC(w,dc);
    static const size less={40,20};
    if (FN(u32,t,58,const size*)(t,&less)) return 5;
    FN(size*,t,54,size*)(t,&got);
    if (got.x!=40 || got.y!=20) return 6;
    return RELEASE(brush) || RELEASE(t) || !DestroyWindow(w) ? 7 : 0;
}

int entry(void) {
    handle factory,t;
    int code;
    if (CoInitializeEx(0,2) || CoCreateInstance(&wic_class,0,1,&wic_id,&wic) ||
        FN(u32,wic,17,u32,u32,const guid*,u32,handle*)(wic,SIDE,SIDE,&pbgra,1,&store) ||
        D2D1CreateFactory(0,&factory_id,0,&factory)) return 1;
    // The target must name the format of its bitmap, or none.
    static const properties swapped={0,28,1,0,0,0,0};
    if (FN(u32,factory,13,handle,const void*,handle*)(factory,store,&swapped,&t)!=0x80070057u) return 2;
    if (FN(u32,factory,13,handle,const void*,handle*)(factory,store,&usual,&t)) return 3;
    if ((code=bitmaps(t))) return 10+code;
    if ((code=gradients(t))) return 20+code;
    if ((code=paths(factory,t))) return 30+code;
    if ((code=layers(factory,t))) return 40+code;
    if ((code=offscreen(t))) return 50+code;
    if (RELEASE(t)) return 4;
    if ((code=windows(factory))) return 60+code;
    if (RELEASE(factory)) return 5;
    return PRINT("Direct2D canvas OK\n") ? 0 : 6;
}
