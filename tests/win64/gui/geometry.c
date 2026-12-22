// Direct2D line and geometry answers are defined in bitmap coordinates at
// pixel centers. The guest uses no native headers or host math functions.
#include "api.h"
int _fltused;
typedef struct { u32 first; u16 second,third; u8 rest[8]; } guid;
typedef struct { int l,t,r,b; } rect;
typedef struct { float l,t,r,b; } bounds;
typedef struct { float x,y; } point;
typedef struct { point center; float rx,ry; } ellipse;
typedef struct { bounds box; float rx,ry; } rounded;
typedef struct { float r,g,b,a; } color;
typedef struct { float xx,xy,yx,yy,x,y; } matrix;
static const guid factory_id={0x06152247,0x6f50,0x465a,{0x92,0x45,0x11,0x8b,0xfd,0x3b,0x60,0x07}};
static const guid dwrite_id={0xb859ee5a,0xd838,0x4b5b,{0xa2,0xe8,0x1a,0xdc,0x7d,0x93,0xdb,0x48}};
static const guid geometry_id={0x2cd906a1,0x12e2,0x11dc,{0x9f,0xed,0,0x11,0x43,0xa0,0x55,0xf9}};
IMPORT u32 D2D1CreateFactory(u32,const guid*,const u32*,handle*);
IMPORT u32 DWriteCreateFactory(u32,const guid*,handle*);
IMPORT handle CreateCompatibleDC(handle);
IMPORT handle CreateDIBSection(handle,const void*,u32,void**,handle,u32);
IMPORT int DeleteDC(handle);
IMPORT int DeleteObject(handle);
IMPORT handle SelectObject(handle,handle);
IMPORT u32 GetPixel(handle,int,int);
typedef u32 (*query)(handle,const guid*,handle*);
typedef u32 (*get)(handle);
typedef void (*act)(handle);
typedef void (*set)(handle,u32);
typedef void (*put)(handle,const void*);
typedef void (*fetch)(handle,void*);
typedef u32 (*make)(handle,const void*,handle*);
typedef u32 (*transform)(handle,handle,const matrix*,handle*);
typedef u32 (*bind_dc)(handle,handle,const rect*);
typedef u32 (*make_brush)(handle,const color*,const void*,handle*);
typedef void (*line)(handle,point,point,handle,float,handle);
typedef void (*fill)(handle,const void*,handle);
typedef void (*stroke)(handle,const void*,handle,float,handle);
typedef void (*paint)(handle,handle,handle,handle);
typedef u32 (*finish)(handle,u64*,u64*);
typedef u32 (*extent)(handle,const matrix*,bounds*);
typedef u32 (*widen)(handle,float,handle,const matrix*,float,bounds*);
typedef u32 (*inside)(handle,point,const matrix*,float,int*);
typedef u32 (*border)(handle,point,float,handle,const matrix*,float,int*);
typedef u32 (*measure)(handle,const matrix*,float,float*);
typedef u32 (*make_format)(handle,const u16*,handle,u32,u32,u32,float,const u16*,handle*);
typedef u32 (*make_layout)(handle,const u16*,u32,handle,float,float,handle*);
typedef void (*draw_layout)(handle,point,handle,handle,u32);
typedef void (*draw_text)(handle,const u16*,u32,handle,const bounds*,handle,u32,u32);
#define SLOT(kind,obj,i) ((kind)(*(void***)(obj))[i])
#define RELEASE(obj) SLOT(get,obj,2)(obj)
#define BEGIN() SLOT(act,target,48)(target)
#define END() SLOT(finish,target,49)(target,0,0)
#define COLOR(c) SLOT(put,brush,8)(brush,&c)
#define CLEAR() SLOT(put,target,47)(target,0)
#define DRAW(g) SLOT(stroke,target,22)(target,g,brush,2,0)
#define FILL(g) SLOT(paint,target,23)(target,g,brush,0)
enum { WIDTH=100,HEIGHT=70,RED=0xff0000,GREEN=0x00ff00,BLUE=255 };
static const u32 info[10]={40,WIDTH,-HEIGHT,0x200001};
static const u32 props[7]={0,87,3};
static const rect area={0,0,WIDTH,HEIGHT};
static const color red={1,0,0,1},green={0,1,0,1},blue={0,0,1,1},white={1,1,1,1};
static const matrix twice={2,0,0,2,1,24},shift={1,0,0,1,2,-1};
static const bounds rectangle={3,10,21,20},source={1,1,7,5};
static const ellipse inner={{34,12},5,5},outer={{34,12},8,8},small={{34,30},4,4};
static const rounded left={{50,4,70,20},4,4},right={{74,4,94,20},4,4},bottom={{50,25,70,37},3,3};
static const u16 text[]={'A',0,'B',0x3a9};
static const bounds text_box={3,43,45,66};
static handle factory,target,brush,original,scaled,disk,round_box,other,alien;
static handle write,format,layout;
static u32 *pixels;
static int hit;
static float value;
static bounds box;
static matrix saved;
static ellipse saved_ellipse;
static rounded saved_round;

static int sq(int n) { return n*n; }
static int capsule(int x,int y,int cx,int cy,int hx,int hy,int radius) {
    // All coordinates doubled so the oracle uses exact integer arithmetic.
    int dx=2*x+1-2*cx,dy=2*y+1-2*cy;
    if (dx<0) dx=-dx;
    if (dy<0) dy=-dy;
    dx-=2*(hx-radius);
    dy-=2*(hy-radius);
    return sq(dx>0?dx:0)+sq(dy>0?dy:0) < sq(2*radius);
}

static u32 answer(int x,int y) {
    if (y<23) {
        if (x<24) {
            if (x>=3 && x<21 && y>=3 && y<5) return RED;
            if (x>=2 && x<22 && y>=9 && y<21 && !(x>=4 && x<20 && y>=11 && y<19)) return RED;
        } else if (x<46) {
            int d=sq(2*x+1-68)+sq(2*y+1-24);
            if (d<100) return GREEN;
            if (d>196 && d<324) return RED;
        } else if (x<72) {
            if (capsule(x,y,60,12,10,8,4)) return BLUE;
        } else if (capsule(x,y,84,12,11,9,5) && !capsule(x,y,84,12,9,7,3)) return RED;
    } else {
        if (x>=2 && x<16 && y>=25 && y<35)
            return x>=4 && x<14 && y>=27 && y<33 ? GREEN:RED;
        if (sq(2*x+1-68)+sq(2*y+1-60)<64) return BLUE;
        if (capsule(x,y,60,31,11,7,4) && !capsule(x,y,60,31,9,5,2)) return RED;
    }
    return 0;
}

int entry(void) {
    if (D2D1CreateFactory(0,&factory_id,0,&factory) ||
        SLOT(make,factory,16)(factory,props,&target)) return 1;
    handle dc=CreateCompatibleDC(0),bm=CreateDIBSection(dc,info,0,(void**)&pixels,0,0);
    handle old=SelectObject(dc,bm);
    if (!dc || !bm || !pixels || !old || SLOT(bind_dc,target,57)(target,dc,&area) ||
        SLOT(make_brush,target,8)(target,&red,0,&brush)) return 2;
    if (SLOT(make,factory,5)(factory,&source,&original) || !original ||
        SLOT(query,original,0)(original,&geometry_id,&other) || other!=original ||
        RELEASE(other)!=1) return 3;
    SLOT(fetch,original,17)(original,&box);
    if (box.l!=1 || box.t!=1 || box.r!=7 || box.b!=5 ||
        SLOT(transform,factory,9)(factory,original,&twice,&scaled) || RELEASE(original)!=1) return 4;
    SLOT(fetch,scaled,17)(scaled,&other);
    SLOT(fetch,scaled,18)(scaled,&saved);
    if (other!=original || RELEASE(other)!=1 || saved.x!=1 || saved.y!=24 ||
        SLOT(extent,scaled,4)(scaled,&shift,&box) ||
        box.l!=5 || box.t!=25 || box.r!=17 || box.b!=33) return 5;
    // The creation transform scales the source rectangle, leaving the
    // requested stroke width at two DIPs.
    if (SLOT(widen,scaled,5)(scaled,2,0,0,.25f,&box) ||
        box.l!=2 || box.t!=25 || box.r!=16 || box.b!=35 ||
        SLOT(border,scaled,6)(scaled,(point){2.5f,28},2,0,0,.25f,&hit) || !hit ||
        SLOT(border,scaled,6)(scaled,(point){1.5f,28},2,0,0,.25f,&hit) || hit ||
        SLOT(inside,scaled,7)(scaled,(point){8,28},0,.25f,&hit) || !hit) return 6;
    if (SLOT(inside,scaled,7)(scaled,(point){16,29},&shift,.25f,&hit) || !hit ||
        SLOT(inside,scaled,7)(scaled,(point){4,29},&shift,.25f,&hit) || hit ||
        SLOT(border,scaled,6)(scaled,(point){4.5f,28},2,0,&shift,.25f,&hit) || !hit) return 20;
    if (SLOT(measure,scaled,13)(scaled,0,.25f,&value) || value!=96 ||
        SLOT(measure,scaled,14)(scaled,0,.25f,&value) || value!=40) return 7;
    const ellipse bad={{1,2},1,-1};
    if (SLOT(make,factory,7)(factory,&bad,&other)!=0x80070057u || other ||
        SLOT(transform,factory,9)(factory,scaled,0,&other)!=0x80004003u || other ||
        SLOT(measure,scaled,13)(scaled,0,-1,&value)!=0x80070057u) return 21;
    if (SLOT(make,factory,7)(factory,&small,&disk) || SLOT(make,factory,6)(factory,&bottom,&round_box))
        return 8;
    SLOT(fetch,disk,17)(disk,&saved_ellipse);
    SLOT(fetch,round_box,17)(round_box,&saved_round);
    if (saved_ellipse.center.x!=34 || saved_ellipse.rx!=4 || saved_round.box.t!=25 ||
        saved_round.ry!=3 || SLOT(measure,disk,13)(disk,0,.0005f,&value) ||
        !(value>50.25f && value<50.28f) ||
        // Curves count as lines within the tolerance; a huge one leaves a square.
        SLOT(measure,disk,13)(disk,0,100,&value) || !(value>31.999f && value<32.001f) ||
        SLOT(measure,disk,14)(disk,0,.25f,&value) || !(value>25.132f && value<25.133f)) return 9;
    if (D2D1CreateFactory(0,&factory_id,0,&alien) ||
        SLOT(make,alien,5)(alien,&source,&other) || RELEASE(alien)!=1) return 10;
    BEGIN();
    FILL(other);
    if (END()!=0x88990012u || RELEASE(other)) return 11;
    BEGIN();
    CLEAR();
    SLOT(set,target,32)(target,1);
    SLOT(line,target,15)(target,(point){3,4},(point){21,4},brush,2,0);
    SLOT(stroke,target,16)(target,&rectangle,brush,2,0);
    SLOT(stroke,target,20)(target,&outer,brush,2,0);
    SLOT(stroke,target,18)(target,&right,brush,2,0);
    COLOR(blue);
    SLOT(fill,target,19)(target,&left,brush);
    FILL(disk);
    COLOR(green);
    SLOT(fill,target,21)(target,&inner,brush);
    FILL(scaled);
    COLOR(red);
    DRAW(scaled);
    DRAW(round_box);
    if (RELEASE(scaled) || RELEASE(round_box) || RELEASE(disk) || END()) return 12;
    for (int y=0;y<40;++y) for (int x=0;x<WIDTH;++x)
        if ((pixels[y*WIDTH+x]&0xffffff)!=answer(x,y)) return 13;
    if (GetPixel(dc,3,4)!=255 || GetPixel(dc,7,29)!=0xff00) return 14;
    if (DWriteCreateFactory(0,&dwrite_id,&write) ||
        SLOT(make_format,write,15)(write,W("Menlo"),0,400,0,5,14,W("en-US"),&format) ||
        SLOT(make_layout,write,18)(write,text,4,format,42,23,&layout) || RELEASE(write)) return 15;
    BEGIN();
    COLOR(white);
    SLOT(draw_text,target,27)(target,text,4,format,&text_box,brush,2,0);
    SLOT(draw_layout,target,28)(target,(point){53,43},layout,brush,2);
    if (RELEASE(format) || RELEASE(layout) || END()) return 16;
    int ink=0,after_nul=0;
    for (int y=43;y<66;++y) for (int x=3;x<45;++x) {
        u32 a=pixels[y*WIDTH+x]&0xffffff;
        if (a!=(pixels[y*WIDTH+x+50]&0xffffff)) return 17;
        ink+=a!=0;
        after_nul+=a!=0 && x>=17;
    }
    if (ink<30 || !after_nul || RELEASE(brush) || RELEASE(target) || RELEASE(factory) ||
        SelectObject(dc,old)!=bm || !DeleteObject(bm) || !DeleteDC(dc)) return 18;
    return PRINT("Direct2D geometry and DrawText OK\n") ? 0 : 19;
}
