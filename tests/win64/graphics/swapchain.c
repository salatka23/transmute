// Owned DXGI guest. Only the logical pixels of this process's hidden window
// are sampled. No frame or image data is obtained from the host desktop.
#include "api.h"

typedef struct object { void** vtable; } object;
typedef struct { u32 first; u16 second,third; u8 rest[8]; } iid;
typedef struct {
    u32 width,height,numerator,denominator,format,scanline,scaling;
    u32 samples,quality,usage,buffers;
    handle window;
    int windowed;
    u32 effect,flags;
} chain_desc;
typedef struct { u32 width,height,mips,layers,format,samples,quality,usage,bind,cpu,misc; } texture_desc;
typedef struct { const void* data; u32 pitch,size; } data;
_Static_assert(sizeof(chain_desc)==72 && __builtin_offsetof(chain_desc,window)==48,"Win64 DXGI descriptor");
_Static_assert(sizeof(texture_desc)==44 && sizeof(data)==16,"Win64 D3D11 texture");
IMPORT u32 D3D11CreateDeviceAndSwapChain(void*,u32,void*,u32,const u32*,u32,u32,const chain_desc*,
                                         object**,object**,u32*,object**);
IMPORT handle CreateWindowExW(u32,const u16*,const u16*,u32,int,int,int,int,handle,handle,handle,handle);
IMPORT int DestroyWindow(handle);
IMPORT int IsWindowVisible(handle);
IMPORT int SetWindowPos(handle,handle,int,int,int,int,u32);
IMPORT handle GetDC(handle);
IMPORT int ReleaseDC(handle,handle);
IMPORT u32 GetPixel(handle,int,int);
IMPORT u32 SetPixel(handle,int,int,u32);

typedef u32 (*query)(object*,const iid*,object**);
typedef u32 (*ref)(object*);
typedef void (*act)(object*);
typedef void (*get_device)(object*,object**);
typedef u32 (*present)(object*,u32,u32);
typedef u32 (*get_buffer)(object*,u32,const iid*,object**);
typedef u32 (*resize)(object*,u32,u32,u32,u32,u32);
typedef u32 (*read_desc)(object*,chain_desc*);
typedef u32 (*get_count)(object*,u32*);
typedef u32 (*fullscreen)(object*,int,object*);
typedef u32 (*state)(object*,int*,object**);
typedef u32 (*make_view)(object*,object*,const void*,object**);
typedef u32 (*make_texture)(object*,const texture_desc*,const data*,object**);
typedef void (*describe)(object*,texture_desc*);
typedef void (*clear)(object*,object*,const float*);
typedef void (*bind)(object*,u32,object**,object*);
typedef void (*copy)(object*,object*,object*);
#define SLOT(kind,obj,slot) ((kind)(obj)->vtable[slot])
#define RELEASE(obj) SLOT(ref,obj,2)(obj)
#define BUFFER() SLOT(get_buffer,chain,9)(chain,0,&texture_iid,&back)
// Presentable buffers permit typed sRGB views of a linear swap chain.
#define VIEW(f) SLOT(make_view,device,9)(device,back,srgb?(const u32[]){f,4,0,0,0}:0,&view)
#define RESIZE(w,h,f) SLOT(resize,chain,13)(chain,0,w,h,f,0)
#define DESC() SLOT(read_desc,chain,12)(chain,&actual)
#define COUNT() SLOT(get_count,chain,17)(chain,&frames)
#define SHOW(sync,flags) SLOT(present,chain,8)(chain,sync,flags)
#define CREATE() D3D11CreateDeviceAndSwapChain(0,1,0,0x20,0,0,7,&desc,&chain,&device,&level,&context)
#define INVALID_CALL 0x887a0001u
#define NOSUCH 0x80004002u

static const iid device_iid={0xdb6f6ddb,0xac77,0x4e88,{0x82,0x53,0x81,0x9d,0xf9,0xbb,0xf1,0x40}};
static const iid texture_iid={0x6f15aaf2,0xd208,0x4e89,{0x9a,0xb4,0x48,0x95,0x35,0xd3,0x4f,0x9c}};
static const iid chain_iid={0x310d36a0,0xd2e7,0x4c0a,{0xaa,0x04,0x6a,0x9d,0x23,0xb8,0x88,0x6a}};
static const iid child_iid={0x1841e5c8,0x16b0,0x489b,{0xbc,0xc8,0x44,0xcf,0xb0,0xd5,0xde,0xae}};
static const float first[]={1,.5f,.25f,1}, last[]={.25f,.5f,1,1};
static chain_desc desc={0,0,0,1,28,0,0,1,0,0x20,1,0,1,0,0},actual;
static texture_desc color={8,6,1,1,28,1};
static object *chain,*device,*context,*back,*view,*other;
static u32 level,frames,pixels[48];
static int full;
static handle hwnd,dc;

static u32 expected(u32 x,u32 y) {
    return (3*x+15) | ((7*y+18)<<8) | ((x+13*y+92)<<16);
}

static int pattern(u32 width,u32 height,u32 format) {
    // A nonuniform texture detects top/bottom inversion, channel order,
    // predictable stretch mapping and row-pitch mistakes.
    for (u32 y=0;y<height;++y) for (u32 x=0;x<width;++x) {
        u32 rgb=expected(x,y);
        if (format==87) rgb=(rgb>>16)|(rgb&0xff00)|((rgb&255)<<16);
        pixels[y*width+x]=rgb|0xff000000u;
    }
    data input={pixels,width*4,width*height*4};
    object* src=0;
    color.width=width; color.height=height; color.format=format;
    if (SLOT(make_texture,device,5)(device,&color,&input,&src) || !src) return 0;
    SLOT(copy,context,47)(context,back,src);
    if (RELEASE(src) || SHOW(1,0)) return 0;
    for (u32 y=0;y<6;++y) for (u32 x=0;x<8;++x)
        if (GetPixel(dc,x,y)!=expected(x*width/8,y*height/6)) return 0;
    return 1;
}

int entry(u32 srgb) {
    hwnd=CreateWindowExW(0,W("STATIC"),W("Swap chain"),0x80000000,0,0,8,6,0,0,GetModuleHandleW(0),0);
    if (!hwnd || IsWindowVisible(hwnd) || !(dc=GetDC(hwnd))) return 1;
    desc.window=(handle)0x777;
    if (!CREATE() || chain || device || context || level) return 2;
    desc.window=hwnd;
    desc.windowed=0;
    if (!CREATE() || chain || device || context || IsWindowVisible(hwnd)) return 3;
    desc.windowed=1;
    if (CREATE() || !chain || !device || !context || level!=0xb000) return 4;
    if (SLOT(query,chain,0)(chain,&chain_iid,&other) || other!=chain || RELEASE(other)!=1 ||
        SLOT(query,chain,0)(chain,&child_iid,&other)!=NOSUCH || other ||
        SLOT(query,chain,7)(chain,&device_iid,&other) || other!=device || !RELEASE(other)) return 5;
    if (DESC() || actual.width!=8 || actual.height!=6 || actual.window!=hwnd || actual.format!=28 ||
        actual.buffers!=1 || !actual.windowed || COUNT() || frames) return 6;
    if (!SLOT(fullscreen,chain,10)(chain,1,0) || SLOT(state,chain,11)(chain,&full,&other) ||
        full || other || IsWindowVisible(hwnd)) return 7;
    if (SLOT(get_buffer,chain,9)(chain,1,&texture_iid,&other)!=INVALID_CALL || other ||
        SLOT(get_buffer,chain,9)(chain,0,&device_iid,&other)!=NOSUCH || other ||
        BUFFER() || !back || RESIZE(4,3,87)!=INVALID_CALL) return 8;
    texture_desc actual_color;
    SLOT(describe,back,10)(back,&actual_color);
    if (actual_color.width!=8 || actual_color.height!=6 || actual_color.format!=28 ||
        actual_color.bind!=0x20 || VIEW(29)) return 9;
    SLOT(clear,context,50)(context,view,first);
    if (SetPixel(dc,2,1,0x123456)!=0x123456 || SHOW(0,1) || COUNT() || frames ||
        GetPixel(dc,2,1)!=0x123456 || !SHOW(5,0) || COUNT() || frames) return 10;
    if (SHOW(0,0) || COUNT() || frames!=1) return 11;
    for (int y=0;y<6;++y) for (int x=0;x<8;++x)
        if (GetPixel(dc,x,y)!=(srgb?0x0089bcff:0x004080ff)) return 12;
    if (!pattern(8,6,28) || COUNT() || frames!=2) return 13;
    SLOT(bind,context,33)(context,1,&view,0);
    if (!RELEASE(back) || !RELEASE(view) || RESIZE(4,3,87)!=INVALID_CALL) return 14;
    SLOT(act,context,110)(context);
    if (!RESIZE(0x7fffffffu,3,87) || DESC() || actual.width!=8 || actual.format!=28 ||
        RESIZE(4,3,87) || DESC() || actual.width!=4 || actual.height!=3 || actual.format!=87 ||
        actual.buffers!=1 || BUFFER()) return 15;
    if (!pattern(4,3,87) || COUNT() || frames!=3 || !RELEASE(back)) return 16;
    if (!ReleaseDC(hwnd,dc) || !SetWindowPos(hwnd,0,0,0,10,7,6) || !(dc=GetDC(hwnd)) ||
        RESIZE(0,0,0) || DESC() || actual.width!=10 || actual.height!=7 || actual.format!=87 ||
        BUFFER() || VIEW(91)) return 17;
    SLOT(clear,context,50)(context,view,last);
    if (SHOW(0,0) || COUNT() || frames!=4 || RELEASE(view)) return 18;
    for (int y=0;y<7;++y) for (int x=0;x<10;++x)
        if (GetPixel(dc,x,y)!=(srgb?0x00ffbc89:0x00ff8040)) return 19;
    if (IsWindowVisible(hwnd) || !ReleaseDC(hwnd,dc) || !DestroyWindow(hwnd) ||
        !SHOW(0,0) || !RESIZE(0,0,0) || COUNT() || frames!=4) return 20;
    // The acquired texture keeps its device alive, even after the surface
    // and swap chain are gone. One final release must free the entire graph.
    if (RELEASE(context) || !RELEASE(device) || RELEASE(chain)) return 21;
    SLOT(get_device,back,3)(back,&other);
    if (other!=device || RELEASE(other)!=1 || RELEASE(back)) return 22;
    return PRINT("DXGI offscreen swap chain OK\n") ? 0 : 23;
}
