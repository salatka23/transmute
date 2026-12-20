#include "api.h"

typedef u64 (*wndproc)(handle,u32,u64,u64);
typedef struct {
    u32 style;
    wndproc proc;
    int class_extra, window_extra;
    handle instance, icon, cursor, background;
    const u16 *menu_name, *class_name;
} window_class;
typedef struct { handle window; u32 id; u64 w,l; u32 time; int x,y; u32 tail; } message;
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
typedef struct { notification hdr; u16 key; u32 flags; } keydown;
typedef struct { notification hdr; int first,last; u32 state,old; } range;
typedef struct {
    notification hdr;
    int index,sub;
    u32 state,old,changed;
    int x,y;
    u64 data;
    u32 keys;
} activation;
_Static_assert(sizeof(message)==48 && sizeof(item)==88 && sizeof(activation)==72 &&
               sizeof(notification)==24 && sizeof(display)==112,"Win64 list notifications");

IMPORT u16 RegisterClassW(const window_class*);
IMPORT int UnregisterClassW(const u16*,handle);
IMPORT handle CreateWindowExW(u32,const u16*,const u16*,u32,int,int,int,int,handle,handle,handle,handle);
IMPORT u64 DefWindowProcW(handle,u32,u64,u64);
IMPORT int InitCommonControlsEx(const u32*);
IMPORT u64 SendMessageW(handle,u32,u64,u64);
IMPORT handle SetFocus(handle);
IMPORT int GetMessageW(message*,handle,u32,u32);
IMPORT int TranslateMessage(const message*);
IMPORT u64 DispatchMessageW(const message*);
IMPORT void PostQuitMessage(int);

#define LV(n,w,l) SendMessageW(list,0x1000+(n),(u64)(w),(u64)(l))
static const u32 classes[]={8,1};
static window_class cls;
static handle list;
static item state;
static int keys,enters,activated,problem,queried,ranges;
static const u16* labels[]={W("folder"),W(""),W("Ω-雪.txt"),W("\U0001f600")};

static u64 proc(handle h,u32 msg,u64 w,u64 l) {
    if (msg==2) PostQuitMessage(0);
    if (msg==0x4e && l) {
        const notification* hdr=(notification*)l;
        if (!list || hdr->from!=list) return 0;
        if (w!=17 || hdr->id!=17) problem=1;
        switch (hdr->code) {
        case -177: {
            item* i=&((display*)l)->row;
            if (i->mask&1) {
                if (i->index<0 || i->index>=100000000 || (activated && i->index)) { problem=2; return 0; }
                if (i->index>3) { i->text=(u16*)W("more"); return 0; }
                queried|=1<<i->index;
                i->text=(u16*)(activated ? W("opened-π") : labels[i->index]);
            }
            break;
        }
        case -155: { // LVN_KEYDOWN
            keydown* k=(keydown*)l;
            static const u16 expected[]={40,16,35,17,36,40,17,16,18,13};
            static const u32 focus[]={0,1,1,99999999,99999999,0,1,1,1,1};
            if (keys>=10 || k->flags || k->key!=expected[keys] || LV(12,-1,1)!=focus[keys])
                problem=3;
            // Shift+End spans all remaining rows. Ctrl+Home moves only focus.
            if ((keys==3 || keys==5) && (LV(50,0,0)!=99999999 || LV(12,-1,2)!=1 ||
                LV(12,49999999,2)!=50000000 || LV(44,0,2) || LV(44,99999999,2)!=2))
                problem=6;
            ++keys;
            break;
        }
        case -115: { // LVN_ODSTATECHANGED
            range* change=(range*)l;
            if (change->state&2) {
                if (change->first!=2 || change->last!=99999999 || (change->old&2))
                    problem=7;
                ++ranges;
            }
            break;
        }
        case -4: ++enters; break; // NM_RETURN
        case -114: { // LVN_ITEMACTIVATE
            activation* a=(activation*)l;
            if (a->index!=1 || a->sub || a->keys!=7 || LV(12,-1,1)!=1 ||
                LV(12,-1,2)!=1 || LV(50,0,0)!=1) problem=4;
            ++activated;
            // Mutation inside the callback must not leave the old focused
            // or selected index live in the smaller virtual list.
            if (!LV(47,1,0) || (int)LV(12,-1,1)!=-1 || LV(50,0,0)) problem=5;
            break;
        }
        }
        return 0;
    }
    return DefWindowProcW(h,msg,w,l);
}

int entry(void) {
    handle self=GetModuleHandleW(0);
    cls.proc=proc; cls.instance=self; cls.class_name=W("KeyParent");
    if (!RegisterClassW(&cls) || !InitCommonControlsEx(classes)) return 1;
    handle parent=CreateWindowExW(0,cls.class_name,0,0x90000000,0,0,260,150,0,0,self,0);
    if (!parent) return 2;
    list=CreateWindowExW(0,W("SysListView32"),0,0x50001001,0,0,250,120,parent,(handle)17,self,0);
    state.state=state.state_mask=3;
    if (!list || !LV(47,100000000,0) || !LV(43,0,&state)) return 3;
    SetFocus(list);
    message m;
    int rc;
    while ((rc=GetMessageW(&m,0,0,0))>0) {
        TranslateMessage(&m);
        DispatchMessageW(&m);
    }
    if (rc || !UnregisterClassW(cls.class_name,self)) return 4;
    if (problem) return 10+problem;
    if (keys!=10 || ranges!=1 || enters!=1 || activated!=1 || queried!=15) return 5;
    return PRINT("GUI list keyboard OK\n") ? 0 : 6;
}
