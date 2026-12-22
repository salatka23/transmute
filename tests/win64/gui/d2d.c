// Independent guest-side Direct2D ABI. The expected images use physical
// bitmap coordinates, without invoking the transform code being tested.
#include "api.h"
int _fltused;

typedef struct { u32 first; u16 second,third; u8 rest[8]; } guid;
typedef struct { int left,top,right,bottom; } rect;
typedef struct { float left,top,right,bottom; } bounds;
typedef struct { float x,y; } pair;
typedef struct { u32 x,y; } uint_pair;
typedef struct { float r,g,b,a; } color;
typedef struct { float m11,m12,m21,m22,x,y; } matrix;
typedef struct { u32 type,format,alpha; float x,y; u32 usage,level; } properties;
typedef struct { float opacity; matrix transform; } brush_properties;
typedef struct {
    u32 size; int width,height; u16 planes,depth;
    u32 compression,length; int xres,yres; u32 colors,important;
} header;
_Static_assert(sizeof(properties)==28 && sizeof(header)==40 && sizeof(brush_properties)==28,
               "Direct2D ABI sizes");
static const guid factory_id={0x06152247,0x6f50,0x465a,{0x92,0x45,0x11,0x8b,0xfd,0x3b,0x60,0x07}};
static const guid dwrite_id={0xb859ee5a,0xd838,0x4b5b,{0xa2,0xe8,0x1a,0xdc,0x7d,0x93,0xdb,0x48}};
static const guid render_id={0x2cd90694,0x12e2,0x11dc,{0x9f,0xed,0,0x11,0x43,0xa0,0x55,0xf9}};
static const guid unknown={0,0,0,{0xc0,0,0,0,0,0,0,0x46}};

IMPORT u32 D2D1CreateFactory(u32,const guid*,const u32*,handle*);
IMPORT u32 DWriteCreateFactory(u32,const guid*,handle*);
IMPORT handle CreateCompatibleDC(handle);
IMPORT handle CreateDIBSection(handle,const header*,u32,void**,handle,u32);
IMPORT int DeleteDC(handle);
IMPORT int DeleteObject(handle);
IMPORT handle SelectObject(handle,handle);
IMPORT u32 GetPixel(handle,int,int);
IMPORT int IntersectClipRect(handle,int,int,int,int);
IMPORT int ExcludeClipRect(handle,int,int,int,int);

typedef u32 (*query)(handle,const guid*,handle*);
typedef u32 (*get)(handle);
typedef void (*act)(handle);
typedef void (*set)(handle,u32);
typedef void (*set_float)(handle,float);
typedef float (*real)(handle);
typedef void (*read_dpi)(handle,float*,float*);
typedef void (*set_dpi)(handle,float,float);
typedef void (*put)(handle,const void*);
typedef void (*fetch)(handle,void*);
// Win64 C++ member functions returning records use an implicit buffer in
// RDX following the object pointer. The buffer address is returned in RAX.
typedef void* (*record)(handle,void*);
typedef u32 (*make_target)(handle,const properties*,handle*);
typedef u32 (*bind_dc)(handle,handle,const rect*);
typedef u32 (*make_brush)(handle,const color*,const brush_properties*,handle*);
typedef void (*fill_rect)(handle,const bounds*,handle);
typedef void (*push_clip)(handle,const bounds*,u32);
typedef void (*tags)(handle,u64,u64);
typedef u32 (*finish)(handle,u64*,u64*);
typedef u32 (*make_format)(handle,const u16*,handle,u32,u32,u32,float,const u16*,handle*);
typedef u32 (*make_layout)(handle,const u16*,u32,handle,float,float,handle*);
typedef void (*text)(handle,pair,handle,handle,u32);
#define SLOT(kind,obj,i) ((kind)(*(void***)(obj))[i])
#define RELEASE(obj) SLOT(get,obj,2)(obj)
#define BEGIN(obj) SLOT(act,obj,48)(obj)
#define END(obj) SLOT(finish,obj,49)(obj,0,0)
#define CLEAR(obj,col) SLOT(put,obj,47)(obj,col)
#define FILL(obj,r,b) SLOT(fill_rect,obj,17)(obj,r,b)
#define MATRIX(obj,m) SLOT(put,obj,30)(obj,m)
#define WRONG_STATE 0x88990001u
#define STACK 0x88990016u
#define WRONG_FACTORY 0x88990012u

enum { WIDE=96, HIGH=68 };
static header dib={40,WIDE,-HIGH,1,32};
static const rect area={4,3,84,63},empty={4,3,4,36};
static properties props={0,87,3,0,0,0,0};
static const matrix identity={1,0,0,1,0,0},twice={2,0,0,2,4,2},rotate={0,1,-1,0,32,5};
static const bounds soft={20.5f,20.25f,23.5f,23.75f},hard={19,18,23,26};
static const bounds tiny={2,12,4,14},angled={0,0,5,4};
static const matrix skew={1,0,1,1,28,21};
static const bounds all={0,0,80,60},stripe={1,1,7,5},clip={2,2,5,4},upright={0,0,3,4};
static const color red={1,0,0,1},green={0,1,0,1},blue={0,0,1,1},white={1,1,1,1};
static const brush_properties brush_style={1,{1,0,0,1,1,2}};
static handle factory,target,brush,dc,bitmap,old,other,second;
static handle write,format,layout,orphan;
static u32 *pixels;
static float dpi_x,dpi_y;
static matrix saved;
static color picked;
static uint_pair pixel;
static pair size;
static u64 first,second_tag;

static int verify_shape(void) {
    for (int y=0;y<HIGH;++y) for (int x=0;x<WIDE;++x) {
        u32 expected=0;
        if (x>=6 && y>=5 && x<82 && y<61 && !(y==10 && x>=14 && x<16)) {
            expected=0x0000ff;
            if (x>=10 && y>=7 && x<22 && y<15) expected=0xff0000;
            if (x>=12 && y>=9 && x<18 && y<13) expected=0x00ff00;
            if (x>=32 && y>=8 && x<36 && y<11) expected=0xff0000;
        }
        if ((pixels[y*WIDE+x]&0xffffff)!=expected) return 0;
    }
    return GetPixel(dc,10,7)==0x0000ff && GetPixel(dc,12,9)==0x00ff00 &&
           GetPixel(dc,8,7)==0xff0000 && GetPixel(dc,14,10)==0xffffffffu;
}

static int verify_text(void) {
    // The second rendering uses D2D1_DRAW_TEXT_OPTIONS_CLIP. Glyph samples
    // inside the ten-DIP layout must match exactly, with no ink past it.
    unsigned ink=0,partial=0,overflow=0,mono=0;
    for (int y=0;y<20;++y) for (int x=0;x<20;++x) {
        u32 a=pixels[(y+27)*WIDE+x+8]&0xffffff;
        u32 b=pixels[(y+27)*WIDE+x+40]&0xffffff;
        u32 c=pixels[(y+27)*WIDE+x+60]&0xffffff;
        if (c!=0 && c!=0xffffff) return 0;
        mono+=c!=0;
        if (b!=(x<10 ? a:0) || a!=(a&255)*0x10101u) return 0;
        ink+=a!=0;
        partial+=a!=0 && a!=0xffffff;
        overflow+=x>=10 && a!=0;
    }
    return ink>8 && partial>0 && overflow>0 && mono>8;
}

int entry(void) {
    if (D2D1CreateFactory(0,&dwrite_id,0,&factory)!=0x80004002u || factory ||
        D2D1CreateFactory(0,&factory_id,0,&factory) || !factory ||
        SLOT(query,factory,0)(factory,&unknown,&other) || other!=factory || RELEASE(other)!=1) return 1;
    SLOT(read_dpi,factory,4)(factory,&dpi_x,&dpi_y);
    if (dpi_x!=96 || dpi_y!=96) return 2;
    make_target create=SLOT(make_target,factory,16);
    props.alpha=2;
    if (!create(factory,&props,&target) || target) return 3;
    props.alpha=3;
    if (create(factory,&props,&target) || !target ||
        SLOT(query,target,0)(target,&render_id,&other) || other!=target || RELEASE(other)!=1) return 4;
    dc=CreateCompatibleDC(0);
    bitmap=CreateDIBSection(dc,&dib,0,(void**)&pixels,0,0);
    if (!dc || !bitmap || !pixels || !(old=SelectObject(dc,bitmap))) return 5;
    bind_dc bind=SLOT(bind_dc,target,57);
    if (!bind(target,(handle)0x777,&area) || !bind(target,dc,&empty) ||
        bind(target,dc,&area) || END(target)!=WRONG_STATE) return 6;
    if (SLOT(record,target,54)(target,&pixel)!=&pixel || pixel.x!=80 || pixel.y!=60 ||
        SLOT(record,target,50)(target,&pixel)!=&pixel || pixel.x!=87 || pixel.y!=3) return 7;
    SLOT(set_dpi,target,51)(target,192,96);
    if (SLOT(record,target,53)(target,&size)!=&size || size.x!=40 || size.y!=60) return 8;
    SLOT(set_dpi,target,51)(target,0,0);
    make_brush solid=SLOT(make_brush,target,8);
    if (solid(target,&red,&brush_style,&brush) || !brush) return 9;
    SLOT(fetch,brush,3)(brush,&other);
    if (other!=factory || RELEASE(other)<1 || SLOT(real,brush,6)(brush)!=1 ||
        SLOT(record,brush,9)(brush,&picked)!=&picked || picked.r!=1 || picked.g!=0) return 10;
    SLOT(fetch,brush,7)(brush,&saved);
    if (saved.x!=1 || saved.y!=2) return 11;
    BEGIN(target);
    BEGIN(target);
    if (END(target)!=WRONG_STATE) return 12;
    BEGIN(target);
    SLOT(tags,target,38)(target,0x100000002ull,0x300000004ull);
    SLOT(push_clip,target,45)(target,&clip,1);
    if (SLOT(finish,target,49)(target,&first,&second_tag)!=STACK ||
        first!=0x100000002ull || second_tag!=0x300000004ull) return 13;
    // Here targets of one factory share a device, and so their brushes; Windows
    // documents that only for some targets. Another factory never takes them.
    static const bounds nothing;
    if (create(factory,&props,&second) || bind(second,dc,&area)) return 14;
    BEGIN(second);
    FILL(second,&nothing,brush);
    if (END(second) || RELEASE(second)) return 15;
    if (D2D1CreateFactory(0,&factory_id,0,&other) || create(other,&props,&second) || bind(second,dc,&area)) return 14;
    BEGIN(second);
    FILL(second,&nothing,brush);
    if (END(second)!=WRONG_FACTORY || RELEASE(second) || RELEASE(other)) return 15;
    if (!IntersectClipRect(dc,6,5,82,61) || !ExcludeClipRect(dc,14,10,16,11)) return 16;
    BEGIN(target);
    CLEAR(target,&blue);
    SLOT(set,target,32)(target,1);
    MATRIX(target,&twice);
    SLOT(fetch,target,31)(target,&saved);
    if (saved.m11!=2 || saved.x!=4 || saved.y!=2 || SLOT(get,target,33)(target)!=1) return 17;
    FILL(target,&stripe,brush);
    SLOT(push_clip,target,45)(target,&clip,1);
    SLOT(put,brush,8)(brush,&green);
    MATRIX(target,&identity);
    FILL(target,&all,brush);
    SLOT(act,target,46)(target);
    SLOT(put,brush,8)(brush,&red);
    MATRIX(target,&rotate);
    FILL(target,&upright,brush);
    if (END(target) || !verify_shape()) return 18;
    BEGIN(target);
    MATRIX(target,&identity);
    CLEAR(target,0);
    SLOT(set_float,brush,4)(brush,.5f);
    FILL(target,&all,brush);
    if (SLOT(finish,target,42)(target,0,0) || (pixels[20*WIDE+15]&0xffffff)!=0x800000 ||
        SLOT(real,brush,6)(brush)!=.5f || END(target)) return 19;
    // A soft clip's fractional coverage applies to the completed group,
    // once. Drawing green before red must not leave a green fringe.
    BEGIN(target);
    CLEAR(target,0);
    SLOT(set_float,brush,4)(brush,1);
    SLOT(push_clip,target,45)(target,&hard,1);
    SLOT(push_clip,target,45)(target,&soft,0);
    SLOT(put,brush,8)(brush,&green);
    FILL(target,&all,brush);
    SLOT(put,brush,8)(brush,&red);
    FILL(target,&all,brush);
    SLOT(act,target,46)(target);
    SLOT(act,target,46)(target);
    if (END(target) || (pixels[23*WIDE+24]&0xffffff)!=0x600000 ||
        (pixels[23*WIDE+25]&0xffffff)!=0xbf0000 || (pixels[24*WIDE+24]&0xffffff)!=0x800000 ||
        (pixels[24*WIDE+25]&0xffffff)!=0xff0000 || (pixels[24*WIDE+27]&0xffffff)!=0) return 29;
    BEGIN(target);
    CLEAR(target,0);
    SLOT(set_dpi,target,51)(target,192,96);
    FILL(target,&tiny,brush);
    SLOT(set_dpi,target,51)(target,96,96);
    MATRIX(target,&skew);
    FILL(target,&angled,brush);
    MATRIX(target,&identity);
    if (END(target) || GetPixel(dc,7,15)!=0 || GetPixel(dc,8,15)!=255 ||
        GetPixel(dc,11,16)!=255 || GetPixel(dc,12,16)!=0 ||
        GetPixel(dc,32,27)!=0 || GetPixel(dc,36,27)!=255 ||
        GetPixel(dc,40,27)!=0) return 30;
    BEGIN(target);
    SLOT(act,target,46)(target);
    if (END(target)!=STACK) return 31;
    if (DWriteCreateFactory(0,&dwrite_id,&write) ||
        SLOT(make_format,write,15)(write,W("Menlo"),0,400,0,5,14,W("en-US"),&format) ||
        SLOT(get,format,1)(format)!=2 || RELEASE(format)!=1) return 20;
    SLOT(set,format,5)(format,1);
    if (SLOT(make_layout,write,18)(write,W("WW"),2,format,10,20,&layout) ||
        RELEASE(format) || RELEASE(write)) return 21;
    BEGIN(target);
    CLEAR(target,0);
    SLOT(set_float,brush,4)(brush,1);
    SLOT(put,brush,8)(brush,&white);
    text draw=SLOT(text,target,28);
    draw(target,(pair){4,24},layout,brush,0);
    draw(target,(pair){36,24},layout,brush,2);
    SLOT(set,target,34)(target,3);
    if (SLOT(get,target,35)(target)!=3) return 34;
    draw(target,(pair){56,24},layout,brush,0);
    if (RELEASE(layout) || END(target) || !verify_text()) return 22;
    props.alpha=1;
    if (create(factory,&props,&second) || bind(second,dc,&area)) return 23;
    BEGIN(second);
    const color translucent={1,0,0,.5f};
    CLEAR(second,&translucent);
    if (END(second) || pixels[20*WIDE+15]!=0x80800000u || RELEASE(second)) return 24;
    if (create(factory,&props,&second) || solid(second,&blue,0,&orphan) || RELEASE(second) ||
        create(factory,&props,&second) || bind(second,dc,&area)) return 32;
    BEGIN(second);
    FILL(second,&all,orphan);
    // The device outlives the target that made the brush.
    if (END(second) || pixels[20*WIDE+15]!=0xff0000ffu || RELEASE(orphan) || RELEASE(second)) return 33;
    // A deleted or replaced selected surface may not be retained by D2D.
    BEGIN(target);
    CLEAR(target,&white);
    if (SelectObject(dc,old)!=bitmap || END(target)!=0x8899000cu ||
        pixels[20*WIDE+15]!=0xff0000ffu || !DeleteObject(bitmap) || !DeleteDC(dc)) return 25;
    BEGIN(target);
    CLEAR(target,&white);
    if (!END(target) || !bind(target,dc,&area)) return 26;
    if (RELEASE(brush) || RELEASE(target) || RELEASE(factory)) return 27;
    return PRINT("Direct2D DC draw and text OK\n") ? 0 : 28;
}
