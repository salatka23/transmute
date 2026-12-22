#include "api.h"

// Public Win64 control record layouts. The guard characters and full-width
// item parameters detect over-copying and accidental 32-bit truncation.
typedef u64 (*wndproc)(handle,u32,u64,u64);
typedef struct {
    u32 style;
    wndproc proc;
    int class_extra, window_extra;
    handle instance, icon, cursor, background;
    const u16 *menu_name, *class_name;
} window_class;
typedef struct { int left,top,right,bottom; } rect;
typedef struct {
    u32 mask;
    int index,sub;
    u32 state,state_mask;
    u16* text;
    int capacity,image;
    u64 data;
    int indent,group;
    u32 count;
    u32 *columns;
    int *formats;
    int group_index;
} item;
typedef struct {
    u32 mask;
    int format,width;
    u16* text;
    int capacity,sub,image,order,minimum,normal,ideal;
} column;
typedef struct {
    u32 mask;
    int width;
    u16* text;
    handle bitmap;
    int capacity,format;
    u64 data;
    int image,order;
    u32 type;
    void* filter;
    u32 state;
} header_item;
typedef struct { handle from; u64 id; int code; } notification;
typedef struct { notification hdr; int index,sub; u32 state,old,changed; int x,y; u64 data; } change;
typedef struct { notification hdr; item row; } display;
typedef struct { int x,y; u32 flags; int index,sub,group; } hit;
typedef struct { u32 flags; const u16* text; u64 data; int x,y,key; } search;
typedef struct { notification hdr; int start; search query; } lookup;
_Static_assert(sizeof(item)==88 && sizeof(column)==56 && sizeof(header_item)==72 &&
    sizeof(notification)==24 && sizeof(change)==64 && sizeof(display)==112,"Win64 record layouts");

IMPORT u16 RegisterClassW(const window_class*);
IMPORT int UnregisterClassW(const u16*,handle);
IMPORT handle CreateWindowExW(u32,const u16*,const u16*,u32,int,int,int,int,handle,handle,handle,handle);
IMPORT int DestroyWindow(handle);
IMPORT int GetClassNameA(handle,char*,int);
IMPORT handle GetParent(handle);
IMPORT u64 DefWindowProcW(handle,u32,u64,u64);
IMPORT int InitCommonControlsEx(const u32*);
IMPORT u64 SendMessageW(handle,u32,u64,u64);
IMPORT handle CreateBitmap(int,int,u32,u32,const void*);
IMPORT int DeleteObject(handle);
IMPORT handle ImageList_Create(int,int,u32,int,int);
IMPORT int ImageList_Add(handle,handle,handle);
IMPORT int ImageList_GetImageCount(handle);
IMPORT int ImageList_Destroy(handle);
IMPORT int UpdateWindow(handle);
IMPORT int InvalidateRect(handle,const rect*,int);
IMPORT handle GetDC(handle);
IMPORT int ReleaseDC(handle,handle);
IMPORT u32 GetPixel(handle,int,int);

#define LV(n,w,l) SendMessageW(list,0x1000+(n),(u64)(w),(u64)(l))
#define HD(n,w,l) SendMessageW(header,0x1200+(n),(u64)(w),(u64)(l))
static const u32 classes[] = {8,1};
static window_class cls;
static const u32 red[] = {0xff0000,0xff0000,0xff0000,0xff0000};
static handle list;
static int inserted, changed, deleted, cleared, requests, veto, removing, failure, compared;
static u64 lastdata;
static int virtual_find,virtual_state;
static search query;
static const u64 tag=0x100000002ull;

static int compare(u64 a,u64 b,u64 context) {
    if (context!=0x200000003ull) failure=1;
    ++compared;
    return a<b ? -1 : a>b;
}

static u64 proc(handle h,u32 msg,u64 w,u64 l) {
    if (msg==0x4e && l) {
        const notification* hdr=(notification*)l;
        if (hdr->from!=list || !list) return 0;
        if (w!=17 || hdr->id!=17) failure=2;
        const change* n=(change*)l;
        switch (hdr->code) {
        case -100: // LVN_ITEMCHANGING: allow nested deletion while changing.
            if (n->changed==8 && (n->state&2)) {
                if (removing) {
                    removing=0;
                    if (!LV(8,n->index,0)) failure=3;
                } else if (veto) return 1;
            }
            break;
        case -101:
            if (n->changed==8 && (n->state&2) && !(n->old&2)) {
                lastdata=n->data;
                ++changed;
            }
            break;
        case -102:
            ++inserted;
            if (n->index<0 || (int)LV(4,0,0)<=n->index) failure=4;
            break;
        case -103: ++deleted; break;
        case -104: ++cleared; return 1; // Suppress LVN_DELETEITEM.
        case -179: { // LVN_ODFINDITEMW
            lookup* find=(lookup*)l;
            if (find->query.flags!=2 || find->query.text[0]!='l') failure=6;
            ++virtual_find;
            return 999999;
        }
        case -177: { // LVN_GETDISPINFOW
            item* i=&((display*)l)->row;
            if (i->mask&8) {
                if (i->index!=999999 || i->state_mask!=0xf000) failure=7;
                i->state=0x2000;
                ++virtual_state;
            }
            if (i->mask&3) ++requests;
            if (i->mask&1) {
                if (i->index==999999) {
                    i->text=(u16*)W("last");
                } else {
                    if (!i->text || i->capacity<3 || i->data!=tag+1) { failure=5; break; }
                    i->text[0]='C'; i->text[1]=0x3a9; i->text[2]=0;
                    i->mask|=0x1000; // LVIF_DI_SETITEM requests caching.
                }
            }
            if (i->mask&2) i->image=7;
            break;
        }
        }
        return 0;
    }
    return DefWindowProcW(h,msg,w,l);
}

static u16 name[]={'N',0x3a9,0};
static u16 text[]={'A',0x3a9,'B',0};
static u16 out[16];
static char class_name[32];
static item row;
static column col;
static header_item head;
static int order[]={1,0},invalid[]={1,1},read_order[2];
int entry(void) {
    handle self=GetModuleHandleW(0);
    cls.proc=proc; cls.instance=self; cls.class_name=W("ListParent");
    if (!RegisterClassW(&cls) || !InitCommonControlsEx(classes)) return 1;
    handle parent=CreateWindowExW(0,cls.class_name,0,0x80000000,0,0,240,136,0,0,self,0);
    if (!parent) return 2;
    list=CreateWindowExW(0,W("SysListView32"),0,0x50000041,0,0,240,120,parent,(handle)17,self,0);
    if (!list) return 3;
    handle header=(handle)LV(31,0,0);
    if (!header || GetParent(header)!=list || GetClassNameA(header,class_name,32)!=11 ||
        class_name[0]!='S' || class_name[3]!='H' || HD(0,0,0)) return 4;
    col.mask=14; col.width=112; col.text=name;
    if (LV(97,0,&col)) return 5;
    name[0]='?'; col.text=(u16*)W("Size"); col.sub=1; col.width=80;
    if (LV(97,1,&col)!=1 || HD(0,0,0)!=2) return 6;
    head.mask=3; head.text=out; head.capacity=16;
    if (!HD(11,0,&head) || head.width!=112 || out[0]!='N' || out[1]!=0x3a9 || out[2]) return 7;
    head.mask=1; head.width=124;
    if (!HD(12,0,&head) || LV(29,0,0)!=124 || !LV(58,2,order) || HD(15,0,0)!=1 ||
        HD(18,2,invalid) || !LV(59,2,read_order) || read_order[0]!=1 || read_order[1]) return 8;
    order[0]=0; order[1]=1;
    if (!HD(18,2,order) || !LV(30,1,86) || LV(29,1,0)!=86) return 9;

    handle images=ImageList_Create(2,2,32,1,1), bitmap=CreateBitmap(2,2,1,32,red);
    if (!images || !bitmap || ImageList_Add(images,bitmap,0) || !DeleteObject(bitmap) ||
        LV(3,1,images) || LV(2,1,0)!=(u64)images) return 10;
    row.mask=7; row.text=text; row.data=tag;
    if (LV(77,0,&row) || inserted!=1 || failure) return 11;
    text[0]='?'; row.text=out; row.capacity=3; row.data=0; row.image=-1;
    out[3]=0xcccc;
    if (!LV(75,0,&row) || row.data!=tag || row.image || out[0]!='A' || out[1]!=0x3a9 ||
        out[2] || out[3]!=0xcccc) return 12;
    row.text=(u16*)W("12"); row.sub=1;
    if (!LV(116,0,&row)) return 13;
    row.text=out; row.capacity=16;
    if (LV(115,0,&row)!=2 || out[0]!='1' || out[1]!='2' || out[2]) return 14;
    rect r={0,1,0,0};
    if (!LV(56,0,&r) || r.left!=124 || r.right-r.left!=86 || r.bottom<=r.top) return 15;
    hit point={r.left+3,r.top+2,0,-1,-1,0};
    if (LV(57,0,&point) || point.index || point.sub!=1 || !point.flags) return 16;
    r.left=1;
    if (!LV(14,0,&r) || !InvalidateRect(list,0,1) || !UpdateWindow(list)) return 17;
    handle dc=GetDC(list);
    if (GetPixel(dc,r.left,r.top)!=255 || !ReleaseDC(list,dc)) return 18;
    row.sub=0; row.state_mask=3; row.state=3; veto=1;
    LV(43,0,&row);
    if (LV(44,0,3) || changed || failure) return 19;
    veto=0;
    if (!LV(43,0,&row) || LV(44,0,3)!=3 || changed!=1 || lastdata!=tag ||
        LV(12,-1,2)!=0 || LV(50,0,0)!=1 || failure) return 20;
    LV(54,0,0x24);
    if (LV(55,0,0)!=0x24 || LV(44,0,0xf000)!=0x1000) return 21;
    row.state_mask=0xf000; row.state=0x2000;
    if (!LV(43,0,&row) || LV(44,0,0xf003)!=0x2003) return 22;

    row.mask=5; row.text=(u16*)-1; row.data=tag+1; row.index=0;
    if (LV(77,0,&row) || LV(4,0,0)!=2 || inserted!=2 || LV(12,-1,2)!=1) return 23;
    row.text=out;
    if (LV(115,0,&row)!=2 || out[0]!='C' || out[1]!=0x3a9 || out[2] ||
        LV(115,0,&row)!=2 || requests!=1 || failure) return 24;
    query.flags=1; query.data=tag;
    if (LV(83,-1,&query)!=1) return 35;
    query.flags=0x28; query.text=W("c");
    if (LV(83,0,&query) || (int)LV(12,0,2)!=1) return 36;
    query.flags=2; query.text=W("missing");
    if ((int)LV(83,-1,&query)!=-1 || LV(44,0,2)) return 37;
    if (!LV(48,0x200000003ull,compare) || !compared || LV(12,-1,2)!=0 || failure) return 25;
    row.mask=4; row.data=0;
    if (!LV(75,0,&row) || row.data!=tag) return 26;
    row.state=0; row.state_mask=2;
    if (!LV(43,-1,&row) || LV(50,0,0)) return 27;
    row.state=2; removing=1;
    LV(43,0,&row);
    if (removing || deleted!=1 || LV(4,0,0)!=1 || LV(50,0,0) || failure) return 28;
    if (!LV(9,0,0) || cleared!=1 || deleted!=1 || LV(4,0,0) || LV(75,0,&row) ||
        !DestroyWindow(list) || ImageList_GetImageCount(images)!=1) return 29;

    list=CreateWindowExW(0,W("SysListView32"),0,0x50001001,0,0,240,120,parent,(handle)17,self,0);
    if (!list || LV(3,1,images) || !LV(47,1000000,0) || LV(4,0,0)!=1000000) return 30;
    row.mask=3; row.index=999999; row.text=out; row.image=-1;
    if (!LV(75,0,&row) || out[0]!='l' || out[3]!='t' || out[4] || row.image!=7 ||
        requests!=2 || failure) return 31;
    int page=(int)LV(40,0,0);
    if (page<1 || SendMessageW(list,0x20a,(u64)(u16)-240<<16,0) || LV(39,0,0)!=6 ||
        SendMessageW(list,0x115,3,0) || LV(39,0,0)!=6+page || SendMessageW(list,0x115,7,0) ||
        LV(39,0,0)!=1000000-page || SendMessageW(list,0x115,6,0) || LV(39,0,0)) return 40;
    query.text=W("last");
    if (LV(83,-1,&query)!=999999 || virtual_find!=1 || !LV(11,0xf000,0) ||
        LV(10,0,0)!=0xf000 || LV(44,999999,0xf000)!=0x2000 || virtual_state!=1 || failure)
        return 38;
    row.state=2; row.state_mask=2;
    if (!LV(43,999999,&row) || LV(50,0,0)!=1 || LV(12,-1,2)!=999999 ||
        !LV(47,8,0) || LV(50,0,0) || LV(4,0,0)!=8) return 32;
    if (LV(47,100000001,0) || LV(4,0,0)!=8 || LV(75,0,&row) || LV(43,8,&row)) return 39;
    if (!DestroyWindow(parent) || ImageList_Destroy(images) ||
        !UnregisterClassW(cls.class_name,self) || failure) return 33;
    return PRINT("GUI list views and headers OK\n") ? 0 : 34;
}
