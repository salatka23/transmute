#include "api.h"

typedef u64 (*wndproc)(handle,u32,u64,u64);
typedef struct {
    u32 style;
    wndproc proc;
    int class_extra, window_extra;
    handle instance, icon, cursor, background;
    const u16 *menu_name, *class_name;
} window_class;
typedef struct { u32 mask; u64 id; u32 state,state_mask; void* text; int capacity,image,selected,children; u64 data; } item;
typedef struct { u64 parent,after; item row; } insertion;
typedef struct { handle from; u64 id; int code; } notification;
typedef struct { notification hdr; u32 action; item old,next; int x,y; } change;
typedef struct { notification hdr; item row; } display;
typedef struct { notification hdr; u16 key; u32 flags; } keydown;
typedef struct { int x,y; u32 flags; u64 id; } hit;
typedef union { u64 token; struct { int left,top,right,bottom; }; } area;
typedef struct { u64 parent; int (*compare)(u64,u64,u64); u64 argument; } sorter;
_Static_assert(sizeof(item)==56 && sizeof(insertion)==72 && sizeof(change)==152 &&
               sizeof(display)==80 && sizeof(hit)==24,"Win64 tree-view notification layouts");

IMPORT u16 RegisterClassW(const window_class*);
IMPORT int UnregisterClassW(const u16*,handle);
IMPORT handle CreateWindowExW(u32,const u16*,const u16*,u32,int,int,int,int,handle,handle,handle,handle);
IMPORT u64 DefWindowProcW(handle,u32,u64,u64);
IMPORT u64 SendMessageW(handle,u32,u64,u64);
IMPORT int InitCommonControlsEx(const u32*);
IMPORT int DestroyWindow(handle);
IMPORT handle ImageList_Create(int,int,u32,int,int);
IMPORT int ImageList_Destroy(handle);
IMPORT int ImageList_GetImageCount(handle);
IMPORT handle SetFocus(handle);
IMPORT handle GetDC(handle);
IMPORT int ReleaseDC(handle,handle);
IMPORT u32 GetPixel(handle,int,int);
#define T(n,w,l) SendMessageW(tree,0x1100+(n),(u64)(w),(u64)(l))
#define NEXT(n,h) T(10,n,h)
#define ROOT ((u64)-65536)
#define FIRST (ROOT+1)
#define LAST (ROOT+2)
#define SORTED (ROOT+3)
#define TAG 0x1234567887650000ull
static const u32 classes[]={8,2};
static window_class cls;
static handle tree;
static u64 root,alpha,beta,other,lazy,late,transient;
static int error,opening,opened,changing,changed,deleted,requests,compared,keys,block_select,block_expand;
static insertion ins;
static item query;
static u16 text[64];

static u64 add(u64 parent,u64 after,const u16* label,u64 tag,int children) {
    ins.parent=parent; ins.after=after;
    ins.row.mask=1|4|64;
    ins.row.text=(void*)label;
    ins.row.data=tag;
    ins.row.children=children;
    return T(50,0,&ins);
}

static u64 proc(handle h,u32 msg,u64 w,u64 l) {
    if (msg!=0x4e || !l) return DefWindowProcW(h,msg,w,l);
    notification *hdr=(notification*)l;
    if (!tree || hdr->from!=tree) return 0;
    if (hdr->id!=17 || w!=17) error=1;
    change* n=(change*)l;
    switch (hdr->code) {
    case -454: // TVN_ITEMEXPANDINGW
        ++opening;
        if (n->action!=2 || (n->next.state&0x20) || n->next.data<TAG) error=2;
        if (n->next.id==lazy && !late) late=add(lazy,LAST,W("late"),TAG+6,0);
        return block_expand;
    case -455:
        if (!(n->next.state&0x20) || !T(39,n->next.id,0x20)) error=3;
        ++opened;
        break;
    case -450:
        if (NEXT(9,0)!=n->old.id || (n->next.id && n->next.data<TAG)) error=4;
        ++changing;
        return block_select;
    case -451:
        if (NEXT(9,0)!=n->next.id || (n->next.id && !(n->next.state&2))) error=5;
        ++changed;
        break;
    case -452: {
        item* r=&((display*)l)->row;
        if (transient && r->id==transient) {
            if (!T(1,0,transient)) error=10;
            r->text=(void*)W("discard");
            break;
        }
        if (!r->id || !(r->mask&1) || r->data!=TAG+4) error=6;
        r->text=(void*)W("表-π");
        r->mask|=0x1000; // TVIF_DI_SETITEM
        ++requests;
        break;
    }
    case -458:
        if (!n->old.id || n->old.data<TAG) error=7;
        ++deleted;
        break;
    case -412:
        if (((keydown*)l)->key!=0x28 || ((keydown*)l)->flags) error=8;
        ++keys;
        break;
    }
    return 0;
}

static int compare(u64 x,u64 y,u64 extra) {
    ++compared;
    if (extra!=TAG || x<TAG || y<TAG || T(5,0,0)!=4) error=9;
    return x==y ? 0 : x>y ? -1 : 1;
}

int entry(void) {
    handle self=GetModuleHandleW(0);
    cls.proc=proc; cls.instance=self; cls.class_name=W("TreeParent");
    if (!RegisterClassW(&cls) || !InitCommonControlsEx(classes)) return 1;
    handle parent=CreateWindowExW(0,cls.class_name,0,0x90000000,0,0,290,190,0,0,self,0);
    tree=CreateWindowExW(0,W("SysTreeView32"),0,0x50000027,0,0,260,120,parent,(handle)17,self,0);
    if (!parent || !tree || T(5,0,0) || NEXT(0,0)) return 2;
    handle images=ImageList_Create(12,12,32,1,1);
    if (!images || T(9,0,images) || T(8,0,0)!=(u64)images) return 3;
    root=add(ROOT,LAST,W("root"),TAG,1);
    beta=add(root,FIRST,W("beta"),TAG+2,0);
    alpha=add(root,SORTED,W("alpha"),TAG+1,0);
    other=add(ROOT,root,(const u16*)-1,TAG+4,0);
    if (!root || !beta || !alpha || !other || T(5,0,0)!=4 || NEXT(0,0)!=root ||
        NEXT(4,root)!=alpha || NEXT(1,alpha)!=beta || NEXT(2,beta)!=alpha ||
        NEXT(3,beta)!=root || NEXT(3,root) || NEXT(6,root)!=other) return 4;
    if (add(0x1234,FIRST,W("bad"),TAG,0) || add(root,other,W("bad"),TAG,0) || T(5,0,0)!=4)
        return 5;
    query.mask=1|4|8; query.id=other; query.text=text; query.capacity=64; query.state_mask=-1;
    if (!T(62,0,&query) || query.data!=TAG+4 || text[0]!=0x8868 || text[2]!=0x3c0 ||
        text[3] || !T(62,0,&query) || requests!=1) return 6;
    char narrow[8]={0};
    query.text=narrow; query.capacity=sizeof(narrow);
    if (!T(12,0,&query) || (u8)narrow[0]!=0xe8 || narrow[3]!='-' || (u8)narrow[4]!=0xcf ||
        (u8)narrow[5]!=0x80 || narrow[6]) return 7;
    query.mask=1; query.text=(void*)"delta";
    if (!T(13,0,&query)) return 8;
    query.text=text; query.capacity=4; text[4]=0xffff;
    if (!T(62,0,&query) || text[0]!='d' || text[2]!='l' || text[3] || text[4]!=0xffff) return 9;

    area hidden;
    hidden.token=alpha;
    if (T(4,1,&hidden) || hidden.token!=alpha) return 27;
    block_expand=1;
    if (T(2,2,root) || opening!=1 || opened || T(39,root,0x20)) return 10;
    block_expand=0;
    if (!T(2,2,root) || opening!=2 || opened!=1 || T(39,root,0x60)!=0x60 ||
        NEXT(6,root)!=alpha || NEXT(7,other)!=beta) return 11;
    if (!T(2,1,root) || !T(2,2,root) || opening!=2 || opened!=1) return 12;
    sorter order={root,compare,TAG};
    if (!T(21,0,&order) || !compared || NEXT(4,root)!=beta ||
        !T(19,0,root) || NEXT(4,root)!=alpha || error) return 13;
    if (!T(11,9,root) || NEXT(9,0)!=root || changed!=1) return 14;
    block_select=1;
    if (T(11,9,beta) || NEXT(9,0)!=root || changed!=1 || changing!=2) return 15;
    block_select=0;
    SetFocus(tree);
    SendMessageW(tree,0x100,0x28,0);
    if (NEXT(9,0)!=alpha || T(39,alpha,2)!=2 || T(39,root,2) || keys!=1 || changed!=2) return 16;
    T(27,20,0);
    T(7,18,0);
    if (T(28,0,0)!=20 || T(6,0,0)!=18 || T(16,0,0)!=6) return 17;
    area r; r.token=alpha;
    if (!T(4,1,&r) || r.top!=20 || r.bottom!=40 || r.left<18 || r.right<=r.left) return 18;
    hit check={r.left+1,r.top+2,0,0};
    if (T(17,0,&check)!=alpha || check.id!=alpha || !(check.flags&4)) return 19;
    if ((u32)T(29,0,0x396115)!=0xffffffffu || T(31,0,0)!=0x396115) return 30;
    SendMessageW(tree,15,0,0);
    handle dc=GetDC(tree);
    // The bottom row is empty, the upper-left belongs to the margin.
    if (!dc || GetPixel(dc,250,109)!=0x396115 || GetPixel(dc,1,1)!=0x396115 ||
        !ReleaseDC(tree,dc)) return 31;
    query.id=alpha; query.mask=8; query.state=0x10; query.state_mask=0x10;
    if (!T(63,0,&query) || T(39,alpha,0x12)!=0x12) return 20;
    lazy=add(ROOT,LAST,W("lazy"),TAG+5,1);
    if (!lazy || !T(2,2,lazy) || !late || NEXT(4,lazy)!=late || T(5,0,0)!=6) return 21;
    if (!T(2,0x8001,lazy) || NEXT(4,lazy) || T(39,lazy,0x60) || deleted!=1 ||
        T(1,0,late) || T(5,0,0)!=5) return 22;
    if (!T(1,0,root) || deleted!=4 || T(5,0,0)!=2 || T(62,0,&query) ||
        NEXT(3,alpha) || NEXT(0,0)!=other) return 23;
    if (!T(1,0,ROOT) || deleted!=6 || T(5,0,0) || error) return 24;
    // A deeply nested tree must not recurse through the host stack on
    // deletion, nor recycle stale HTREEITEMs when the tree becomes empty.
    u64 cursor=ROOT;
    for (unsigned j=0;j<1024;j++) {
        cursor=add(cursor,LAST,W("level"),TAG+j,0);
        if (!cursor || cursor==alpha || cursor==root) return 28;
    }
    T(20,0,cursor);
    u64 row=NEXT(5,0);
    SendMessageW(tree,0x20a,120ull<<16,0); // the wheel scrolls three rows
    for (int j=0;j<3;++j) row=NEXT(7,row);
    if (!row || NEXT(5,0)!=row) return 33;
    SendMessageW(tree,0x115,6,0); // SB_TOP
    if (NEXT(5,0)!=NEXT(0,0)) return 34;
    if (T(5,0,0)!=1024 || !T(1,0,0) || T(5,0,0) || deleted!=1030 ||
        T(1,0,cursor) || error) return 29;
    // During a callback the parent may synchronously remove the requested
    // item. Do not copy stale text or the deleted item's metadata back.
    transient=add(ROOT,LAST,(const u16*)-1,TAG+7,0);
    query.mask=1|4; query.id=transient; query.data=0x1234; query.text=text;
    query.capacity=64; text[0]=0x1234;
    if (!transient || T(62,0,&query) || T(5,0,0) || text[0]!=0x1234 ||
        query.data!=0x1234 || deleted!=1031 || error) return 32;
    if (!DestroyWindow(parent) || !UnregisterClassW(cls.class_name,self) ||
        ImageList_GetImageCount(images) || !ImageList_Destroy(images)) return 25;
    return PRINT("GUI tree views OK\n") ? 0 : 26;
}
