// Discover the synthetic display through DXGI and independently through
// user32. Present an owned texture through an explicitly selected adapter.
#include "quad.h"
int _fltused;

typedef struct { u32 first; u16 second,third; u8 rest[8]; } iid;
typedef struct { int l,t,r,b; } rect;
typedef struct { u16 name[128]; u32 vendor,device,subsys,revision; u64 dedicated,system,shared,luid; } adapter_desc;
typedef struct { adapter_desc base; u32 flags; } adapter_desc1;
typedef struct { u16 name[32]; rect bounds; u32 attached,rotation; handle monitor; } output_desc;
typedef struct { u32 size; rect bounds,work; u32 flags; u16 name[32]; } monitor_info;
typedef struct { u32 width,height,numerator,denominator,format,scanline,scaling; } mode;
typedef struct { mode image; u32 samples,quality,usage,buffers; handle window; u32 windowed,effect,flags; } chain_desc;
_Static_assert(sizeof(adapter_desc)==304 && sizeof(adapter_desc1)==312 &&
               __builtin_offsetof(adapter_desc,luid)==296,"DXGI_ADAPTER_DESC1 layout");
_Static_assert(sizeof(output_desc)==96 && __builtin_offsetof(output_desc,monitor)==88 &&
               sizeof(monitor_info)==104 && sizeof(mode)==28 && sizeof(chain_desc)==72,"DXGI output ABI");

IMPORT u32 CreateDXGIFactory(const iid*,object**);
IMPORT u32 CreateDXGIFactory1(const iid*,object**);
IMPORT u32 CreateDXGIFactory2(u32,const iid*,object**);
IMPORT handle CreateWindowExW(u32,const u16*,const u16*,u32,int,int,int,int,handle,handle,handle,handle);
IMPORT int DestroyWindow(handle);
IMPORT int IsWindowVisible(handle);
IMPORT handle GetDC(handle);
IMPORT int ReleaseDC(handle,handle);
IMPORT u32 GetPixel(handle,int,int);
IMPORT handle MonitorFromWindow(handle,u32);
IMPORT int GetMonitorInfoW(handle,monitor_info*);
IMPORT int GetSystemMetrics(int);
typedef u32 (*query)(object*,const iid*,object**);
typedef u32 (*enumerate)(object*,u32,object**);
typedef u32 (*acquire)(object*,object**);
typedef u32 (*read_info)(object*,void*);
typedef u32 (*modes)(object*,u32,u32,u32*,mode*);
typedef u32 (*closest)(object*,const mode*,mode*,object*);
typedef u32 (*associate)(object*,handle,u32);
typedef u32 (*make_chain)(object*,object*,const chain_desc*,object**);
typedef u32 (*get_buffer)(object*,u32,const iid*,object**);
typedef u32 (*present)(object*,u32,u32);
typedef u32 (*residency)(object*,object**,u32*,u32);
#define GET(obj,n,id,out) SLOT(query,obj,n)(obj,&id,&out)
#define ENUM(obj,n,i,out) SLOT(enumerate,obj,n)(obj,i,&out)
#define INFO(obj,n,out) SLOT(read_info,obj,n)(obj,&out)
#define ASSOC(h,f) SLOT(associate,factory,8)(factory,h,f)
#define CHAIN() SLOT(make_chain,factory,10)(factory,device,&desc,&chain)
#define INVALID_CALL 0x887a0001u
#define NOT_FOUND 0x887a0002u
#define MORE_DATA 0x887a0003u
#define NO_INTERFACE 0x80004002u

static const iid unknown={0,0,0,{0xc0,0,0,0,0,0,0,0x46}};
static const iid factory_id={0x7b7166ec,0x21c7,0x44ae,{0xb2,0x1a,0xc9,0xae,0x32,0x1a,0xe3,0x69}};
static const iid factory1_id={0x770aae78,0xf26f,0x4dba,{0xa8,0x29,0x25,0x3c,0x83,0xd1,0xb3,0x87}};
static const iid adapter_id={0x2411e7e1,0x12ac,0x4ccf,{0xbd,0x14,0x97,0x98,0xe8,0x53,0x4d,0xc0}};
static const iid adapter1_id={0x29038f61,0x3839,0x4626,{0x91,0xfd,0x08,0x68,0x79,0x01,0x1a,0x05}};
static const iid output_id={0xae02eedb,0xc735,0x4690,{0x8d,0x52,0x5a,0x8d,0xc2,0x02,0x13,0xaa}};
static const iid device_id={0xdb6f6ddb,0xac77,0x4e88,{0x82,0x53,0x81,0x9d,0xf9,0xbb,0xf1,0x40}};
static const iid dxgi_id={0x54ec77fa,0x1377,0x44e6,{0x8c,0x32,0x88,0xfd,0x5f,0x44,0xc8,0x4c}};
static const iid texture_id={0x6f15aaf2,0xd208,0x4e89,{0x9a,0xb4,0x48,0x95,0x35,0xd3,0x4f,0x9c}};

static object *factory,*adapter,*output,*device,*alias,*context,*chain,*back,*other;
static adapter_desc1 card;
static output_desc display;
static monitor_info info={sizeof(monitor_info)};
static chain_desc desc={{0,0,0,1,28,0,0},1,0,0x20,1,0,1,0,0};
static handle hwnd,dc;
static u32 pixels[8][12];

static int same(object* owner,u32 slot,const iid* id,object* expected) {
    object* result;
    return !SLOT(query,owner,slot)(owner,id,&result) && result==expected && DROP(result);
}

static int display_modes(void) {
    if (INFO(output,7,display) || display.monitor!=MonitorFromWindow(hwnd,1) ||
        !GetMonitorInfoW(display.monitor,&info) || !display.attached || display.rotation!=1) return 0;
    for (u32 i=0;i<32;++i) if (display.name[i]!=info.name[i]) return 0;
    if (display.bounds.l!=info.bounds.l || display.bounds.t!=info.bounds.t ||
        display.bounds.r!=info.bounds.r || display.bounds.b!=info.bounds.b ||
        display.bounds.r!=GetSystemMetrics(0) || display.bounds.b!=GetSystemMetrics(1)) return 0;
    modes list=SLOT(modes,output,8);
    u32 n=0;
    if (list(output,28,0,&n,0) || n!=1) return 0;
    mode actual;
    actual.width=0x5a5a;
    n=0;
    if (list(output,28,0,&n,&actual)!=MORE_DATA || n!=1 || actual.width!=0x5a5a) return 0;
    if (list(output,28,0,&n,&actual) || n!=1 || actual.width!=1920 || actual.height!=1080 ||
        actual.numerator!=60 || actual.denominator!=1 || actual.format!=28) return 0;
    mode wanted={800,600,0,0,87};
    if (SLOT(closest,output,9)(output,&wanted,&actual,0) || actual.width!=1920 ||
        actual.height!=1080 || actual.format!=87 || list(output,71,0,&n,0) || n) return 0;
    return 1;
}

static int default_path(void) {
    object *d,*x,*a,*f;
    adapter_desc primary;
    if (D3D11CreateDevice(0,1,0,0,0,0,7,&d,0,0) || GET(d,0,dxgi_id,x) ||
        SLOT(acquire,x,7)(x,&a) || INFO(a,8,primary) || primary.luid!=card.base.luid ||
        GET(a,6,factory1_id,f) || !SLOT(count,f,13)(f)) return 0;
    // The DXGI device is a second interface on the original D3D11 object.
    if (!DROP(d) || !same(x,0,&unknown,d) || DROP(x) || DROP(a) || DROP(f)) return 0;
    return 1;
}

static u32 color(u32 x,u32 y) {
    return 0x11+x*13+((0x22+y*17)<<8)+((0x33+x*5+y*9)<<16);
}

int entry(void) {
    if (CreateDXGIFactory(&factory_id,&other) || DROP(other)) return 1;
    if (CreateDXGIFactory2(0,&factory1_id,&other) || DROP(other) ||
        !CreateDXGIFactory2(2,&factory1_id,&other) || other ||
        CreateDXGIFactory1(&output_id,&other)!=NO_INTERFACE || other) return 2;
    if (CreateDXGIFactory1(&factory1_id,&factory) || !SLOT(count,factory,13)(factory) ||
        !same(factory,0,&factory_id,factory)) return 3;
    if (ENUM(factory,12,0,adapter) || ENUM(factory,7,0,other) || other!=adapter || !DROP(other) ||
        ENUM(factory,12,1,other)!=NOT_FOUND || other ||
        SLOT(enumerate,factory,7)(factory,0,0)!=INVALID_CALL) return 4;
    if (!same(adapter,0,&adapter_id,adapter) || !same(adapter,6,&factory1_id,factory) ||
        !same(adapter,0,&adapter1_id,adapter) || INFO(adapter,10,card)) return 5;
    struct { adapter_desc base; u64 canary; } basic;
    basic.canary=0x1234567887654321ull;
    if (INFO(adapter,8,basic) || basic.canary!=0x1234567887654321ull || !card.base.name[0] ||
        !card.base.luid || !card.base.shared || card.base.dedicated || card.flags) return 6;
    for (u32 i=0;i<sizeof(adapter_desc);++i)
        if (((u8*)&basic)[i]!=((u8*)&card)[i]) return 7;
    if (ENUM(adapter,7,0,output) || ENUM(adapter,7,1,other)!=NOT_FOUND || other ||
        !same(output,6,&adapter_id,adapter) || !same(output,0,&output_id,output)) return 8;
    hwnd=CreateWindowExW(0,W("STATIC"),W("Adapter"),0x80000000,0,0,12,8,0,0,GetModuleHandleW(0),0);
    if (!hwnd || IsWindowVisible(hwnd) || !(dc=GetDC(hwnd)) || !display_modes()) return 9;
    handle associated;
    if (ASSOC((handle)1,0)!=INVALID_CALL || !ASSOC(hwnd,8) ||
        ASSOC(hwnd,3) || INFO(factory,9,associated) || associated!=hwnd) return 10;

    if (!D3D11CreateDevice(adapter,1,0,0,0,0,7,&device,0,&context) || device || context ||
        D3D11CreateDevice(adapter,0,0,0x20,0,0,7,&device,0,&context)) return 11;
    if (GET(device,0,dxgi_id,alias) || alias==device || !same(alias,0,&unknown,device) ||
        !same(alias,0,&device_id,device) || !same(device,0,&dxgi_id,alias) ||
        !same(alias,6,&adapter1_id,adapter) || SLOT(acquire,alias,7)(alias,&other) ||
        other!=adapter || !DROP(other)) return 12;
    if (!default_path()) return 13;
    desc.window=(handle)1;
    if (CHAIN()!=INVALID_CALL || chain) return 14;
    desc.window=hwnd;
    desc.windowed=0;
    if (!CHAIN() || chain) return 15;
    desc.windowed=1;
    if (CHAIN() || !same(chain,6,&factory_id,factory) || !same(chain,7,&dxgi_id,alias) ||
        SLOT(acquire,chain,15)(chain,&other) || other!=output || !DROP(other)) return 16;
    if (SLOT(get_buffer,chain,9)(chain,0,&texture_id,&back)) return 17;
    u32 resident=0;
    if (SLOT(residency,alias,9)(alias,&back,&resident,1) || resident!=1) return 18;
    for (u32 y=0;y<8;++y) for (u32 x=0;x<12;++x) pixels[y][x]=color(x,y)|0xff000000;
    texture image={12,8,1,1,28,1};
    initial upload={pixels,48,sizeof(pixels)};
    if (TEXTURE(image,&upload,other)) return 19;
    SLOT(copy,context,47)(context,back,other);
    if (DROP(other) || SLOT(present,chain,8)(chain,0,0)) return 20;
    for (u32 y=0;y<8;++y) for (u32 x=0;x<12;++x)
        if (GetPixel(dc,x,y)!=color(x,y)) return 21;
    if (ASSOC(0,0) || INFO(factory,9,associated) || associated || IsWindowVisible(hwnd) ||
        !ReleaseDC(hwnd,dc) || !DestroyWindow(hwnd)) return 22;
    if (!DROP(factory) || !DROP(adapter) || DROP(output) || DROP(context) ||
        !DROP(alias) || !DROP(device) || DROP(chain)) return 23;
    // The last back-buffer reference keeps the device, adapter and factory alive.
    if (!same(device,0,&dxgi_id,alias) || !same(adapter,6,&factory_id,factory) || DROP(back)) return 24;
    return PRINT("DXGI adapter, COM identity and 96 pixels verified\n") ? 0 : 25;
}
