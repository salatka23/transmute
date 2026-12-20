#include "api.h"

typedef u64 (*wndproc)(handle,u32,u64,u64);
typedef struct {
    u32 style;
    wndproc proc;
    int class_extra, window_extra;
    handle instance, icon, cursor, background;
    const u16 *menu_name, *class_name;
} window_class;
typedef struct { int left,top,right,bottom; } rect;
typedef struct { handle from; u64 id; int code; } notification;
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
typedef struct { notification hdr; item row; } display;
typedef struct {
    notification hdr;
    int index,sub;
    u32 state,old,changed;
    int x,y;
    u64 data;
    u32 keys;
} activation;
_Static_assert(sizeof(item)==88 && sizeof(activation)==72 &&
               sizeof(notification)==24 && sizeof(display)==112,"Win64 list notifications");

IMPORT u16 RegisterClassW(const window_class*);
IMPORT int UnregisterClassW(const u16*,handle);
IMPORT handle CreateWindowExW(u32,const u16*,const u16*,u32,int,int,int,int,handle,handle,handle,handle);
IMPORT u64 DefWindowProcW(handle,u32,u64,u64);
IMPORT int InitCommonControlsEx(const u32*);
IMPORT u64 SendMessageW(handle,u32,u64,u64);
IMPORT handle SetFocus(handle);
IMPORT handle GetFocus(void);
IMPORT handle GetParent(handle);
IMPORT int IsWindow(handle);
IMPORT int DestroyWindow(handle);

#define SEND(h,n,w,l) SendMessageW(h,n,(u64)(w),(u64)(l))
#define LV(n,w,l) SEND(list,0x1000+(n),w,l)
#define TAG(i) (0x123400000000ull+(u64)(i))

static const u32 classes[]={8,1};
static window_class cls;
static handle list,editor;
static item row;
static u16 buffer[64];
static int clicks,doubles,activated,problem,starts,ends,discarded,stored;
static int prevent,reject,delete_on_end,delete_on_click,cancel_on_begin,ansi,expect,index;
static const u16* edited;
static u64 point;

static int equal(const u16* a,const u16* b) {
    if (!a || !b) return a==b;
    while (*a && *a==*b) { ++a; ++b; }
    return *a==*b;
}

static int label(int i,const u16* expected) {
    row.sub=0;
    row.text=buffer;
    row.capacity=64;
    buffer[0]=0xffff;
    LV(115,i,&row);
    return equal(buffer,expected);
}

static u64 proc(handle h,u32 msg,u64 w,u64 l) {
    if (msg!=0x4e || !l) return DefWindowProcW(h,msg,w,l);
    const notification* hdr=(notification*)l;
    if (!list || hdr->from!=list) return 0;
    if (w!=17 || hdr->id!=17) problem=1;
    item* i=&((display*)l)->row;
    switch (hdr->code) {
    case -2: case -3: case -114: { // NM_CLICK, NM_DBLCLK, LVN_ITEMACTIVATE
        activation* a=(activation*)l;
        if (a->index!=index || a->sub || a->keys!=(u32)expect ||
            a->x!=(int)(point&0xffff) || a->y!=(int)(point>>16)) problem=2;
        if (hdr->code==-2) ++clicks;
        if (hdr->code==-3) {
            ++doubles;
            if (delete_on_click && !LV(8,index,0)) problem=10;
        }
        if (hdr->code==-114) ++activated;
        break;
    }
    case -175: case -105: // LVN_BEGINLABELEDITW/A
        ++starts;
        editor=(handle)LV(24,0,0);
        if (!editor || GetParent(editor)!=list || !IsWindow(editor) ||
            i->index!=index || i->sub || ansi!=(hdr->code==-105)) problem=3;
        if (!SEND(editor,13,64,buffer) || !equal(buffer,edited)) problem=4;
        if (cancel_on_begin) {
            edited=0;
            LV(179,0,0);
        }
        return prevent;
    case -176: case -106: // LVN_ENDLABELEDITW/A
        ++ends;
        if (i->index!=index || i->sub || ansi!=(hdr->code==-106)) problem=5;
        if (!i->text) ++discarded;
        if (ansi) {
            const char* text=(const char*)i->text;
            if (!text || text[0]!='x' || text[1]) problem=6;
        } else if (!equal(i->text,edited)) problem=7;
        if (delete_on_end && !LV(8,index,0)) problem=8;
        return !reject;
    case -177: // LVN_GETDISPINFOW
        if (i->mask&1) i->text=(u16*)(stored ? W("new") : W("callback"));
        break;
    case -178: // LVN_SETDISPINFOW
        if (i->index!=2 || i->sub || i->data!=TAG(2) || !equal(i->text,W("new"))) problem=9;
        ++stored;
        break;
    }
    return 0;
}

static int mouse(int i,int mods,int dbl) {
    rect r={0};
    if (!LV(14,i,&r)) return 0;
    index=i;
    expect=(mods&8 ? 2 : 0)|(mods&4 ? 4 : 0);
    point=((u64)(r.top+5)<<16)|12;
    SEND(list,dbl ? 0x203 : 0x201,mods|1,point);
    SEND(list,0x202,mods,point);
    return !problem && GetFocus()==list;
}

static int begin(int i,const u16* old) {
    index=i;
    edited=old;
    editor=0;
    handle result=(handle)LV(ansi ? 23 : 118,index,0);
    return result && result==editor && GetFocus()==result && (handle)LV(24,0,0)==result;
}

static int finish(u32 key,const u16* value) {
    edited=value;
    SEND(editor,0x100,key,0);
    return !problem && !IsWindow(editor) && !LV(24,0,0) && GetFocus()==list;
}

int entry(void) {
    handle self=GetModuleHandleW(0);
    cls.proc=proc; cls.instance=self; cls.class_name=W("ListParent");
    if (!RegisterClassW(&cls) || !InitCommonControlsEx(classes)) return 1;
    handle parent=CreateWindowExW(0,cls.class_name,0,0x90000000,0,0,260,190,0,0,self,0);
    if (!parent) return 2;
    list=CreateWindowExW(0,W("SysListView32"),0,0x50000201,0,0,250,160,parent,(handle)17,self,0);
    if (!list) return 3;
    row.mask=5;
    for (int i=0;i<4;i++) {
        row.index=i; row.data=TAG(i);
        row.text=(u16*)(i==0 ? W("zero") : i==1 ? W("one") : i==2 ? (const u16*)-1 : W("three"));
        if (LV(77,0,&row)!=(u64)i) return 4;
    }
    if (!mouse(0,0,0) || clicks!=1 || LV(44,0,3)!=3 || LV(66,0,0)) return 5;
    if (!mouse(1,8,0) || clicks!=2 || LV(50,0,0)!=2 || LV(12,-1,1)!=1) return 6;
    if (!mouse(0,0,0) || !mouse(2,4,0) || LV(50,0,0)!=3 || LV(12,-1,1)!=2) return 7;
    if (!mouse(1,0,0) || !mouse(1,0,1) || doubles!=1 || activated!=1 || LV(50,0,0)!=1) return 8;
    LV(54,0x40,0x40); // LVS_EX_ONECLICKACTIVATE
    if (!mouse(0,0,0) || activated!=2 || clicks!=6) return 9;
    LV(54,0x40,0);

    if (LV(118,7,0) || LV(24,0,0) || starts) return 10;
    prevent=1;
    if (begin(0,W("zero")) || !editor || IsWindow(editor) || starts!=1 || ends) return 11;
    prevent=0;
    if (!begin(0,W("zero")) || SEND(editor,0xb0,0,0)!=0x40000) return 12;
    SEND(editor,0x102,0x3a9,0);
    SEND(editor,0x102,0x96ea,0);
    if (!finish(13,W("Ω雪")) || !label(0,W("Ω雪")) || ends!=1) return 13;
    if (!begin(0,W("Ω雪"))) return 14;
    SEND(editor,0x102,'z',0);
    reject=1;
    if (!finish(13,W("z")) || !label(0,W("Ω雪"))) return 15;
    reject=0;
    if (!begin(0,W("Ω雪"))) return 16;
    SEND(editor,0x102,'q',0);
    if (!finish(27,0) || !begin(0,W("Ω雪")) || !finish(13,0) || discarded!=2) return 17;
    if (!begin(0,W("Ω雪"))) return 18;
    edited=0;
    LV(179,0,0);
    if (IsWindow(editor) || discarded!=3 || !begin(0,W("Ω雪"))) return 19;
    edited=0;
    LV(118,-1,0);
    if (IsWindow(editor) || discarded!=4 || !begin(1,W("one"))) return 20;
    edited=0;
    SEND(list,0x1f,0,0); // WM_CANCELMODE
    if (IsWindow(editor) || discarded!=5) return 21;

    ansi=1;
    if (!SEND(list,0x2005,0,0) || !begin(1,W("one"))) return 22;
    SEND(editor,0x102,'x',0);
    if (!finish(13,W("x")) || !label(1,W("x"))) return 23;
    ansi=0;
    if (SEND(list,0x2005,1,0) || !begin(2,W("callback"))) return 24;
    if (!SEND(editor,12,0,W("new")) || !finish(13,W("new")) || stored!=1 || !label(2,W("new")))
        return 25;

    // The guest may remove the edited row before accepting an edit. Never
    // assign the old editor's text to the item which slid into its place.
    delete_on_end=1;
    if (!begin(1,W("x"))) return 26;
    SEND(editor,0x102,'y',0);
    if (!finish(13,W("y")) || LV(4,0,0)!=3 || !label(1,W("new"))) return 27;
    delete_on_end=0;
    if (!begin(0,W("Ω雪"))) return 28;
    SEND(editor,0x102,'a',0);
    edited=W("a");
    SetFocus(parent);
    if (GetFocus()!=parent || IsWindow(editor) || !label(0,edited)) return 29;
    SetFocus(list);
    cancel_on_begin=1;
    if (begin(0,W("a")) || !editor || IsWindow(editor) || discarded!=6) return 30;
    delete_on_click=1;
    if (!mouse(2,0,1) || doubles!=2 || activated!=2 || LV(4,0,0)!=2) return 31;
    if (problem || starts!=13 || ends!=12) return 40+problem;
    if (!DestroyWindow(parent) || !UnregisterClassW(cls.class_name,self)) return 51;
    return PRINT("GUI list mouse and editing OK\n") ? 0 : 52;
}
