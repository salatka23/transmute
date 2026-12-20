#include "api.h"

typedef u64 (*wndproc)(handle,u32,u64,u64);
typedef struct {
    u32 style;
    wndproc proc;
    int class_extra, window_extra;
    handle instance, icon, cursor, background;
    const u16 *menu_name, *class_name;
} window_class;
typedef struct {
    u32 mask;
    long long index;
    u16* text;
    int capacity,image,selected,overlay,indent;
    u64 data;
} item;
typedef struct { handle from; u64 id; int code; } notification;
typedef struct { notification hdr; item row; } event;
typedef struct { int left,top,right,bottom; } rect;
_Static_assert(sizeof(item)==56 && __builtin_offsetof(item,data)==48 &&
               sizeof(notification)==24 && sizeof(event)==80,"Win64 combo record layout");

IMPORT u16 RegisterClassW(const window_class*);
IMPORT int UnregisterClassW(const u16*,handle);
IMPORT handle CreateWindowExW(u32,const u16*,const u16*,u32,int,int,int,int,handle,handle,handle,handle);
IMPORT int DestroyWindow(handle);
IMPORT int IsWindow(handle);
IMPORT int IsChild(handle,handle);
IMPORT int GetClassNameA(handle,char*,int);
IMPORT int GetWindowTextW(handle,u16*,int);
IMPORT int SetWindowTextW(handle,const u16*);
IMPORT handle SetFocus(handle);
IMPORT handle GetParent(handle);
IMPORT u64 DefWindowProcW(handle,u32,u64,u64);
IMPORT int InitCommonControlsEx(const u32*);
IMPORT u64 SendMessageW(handle,u32,u64,u64);
IMPORT handle CreateBitmap(int,int,u32,u32,const void*);
IMPORT int DeleteObject(handle);
IMPORT handle ImageList_Create(int,int,u32,int,int);
IMPORT int ImageList_Add(handle,handle,handle);
IMPORT int ImageList_Destroy(handle);
IMPORT int UpdateWindow(handle);
IMPORT int InvalidateRect(handle,const rect*,int);
IMPORT handle GetDC(handle);
IMPORT int ReleaseDC(handle,handle);
IMPORT u32 GetPixel(handle,int,int);
IMPORT int GetClientRect(handle,rect*);

#define EX(n,w,l) SendMessageW(box,0x400+(n),(u64)(w),(u64)(l))
#define CB(n,w,l) SendMessageW(box,(n),(u64)(w),(u64)(l))
static const u32 classes[]={8,0x200};
static window_class cls;
static const u32 pixels[]={0xff0000,0xff0000,0xff0000,0xff0000};
static u16 label[]={'A',0x3a9,'B',0},out[32];
static char name[16];
static handle box;
static item row;
static int inserted,deleted,requests,selection,edits,fail,remove_on_request;
static u64 removed;
static const u64 tag=0x1234567800000042ull;

static u64 proc(handle h,u32 msg,u64 w,u64 l) {
    if (msg==0x111 && box && (handle)l==box) {
        if ((w&0xffff)!=17) fail=1;
        if ((w>>16)==1) ++selection;
        if ((w>>16)==5) ++edits;
    }
    if (msg==0x4e && l) {
        event* e=(event*)l;
        if (!box || e->hdr.from!=box) return 0;
        if (w!=17 || e->hdr.id!=17) fail=2;
        if (e->hdr.code==-801) { // CBEN_INSERTITEM
            ++inserted;
            if (e->row.index<0 || (int)CB(0x146,0,0)<=e->row.index) fail=3;
        }
        if (e->hdr.code==-802) {
            ++deleted;
            removed=e->row.data;
        }
        if (e->hdr.code==-807) { // CBEN_GETDISPINFOW
            ++requests;
            if (remove_on_request) {
                remove_on_request=0;
                if (CB(0x144,e->row.index,0)!=1) fail=5;
                e->row.text=(u16*)W("Deleted");
                return 0;
            }
            if (e->row.index!=1 || e->row.data!=tag+1 || !(e->row.mask&1)) fail=4;
            e->row.text=(u16*)W("Callback");
            e->row.mask|=0x10000000;
        }
        return 0;
    }
    return DefWindowProcW(h,msg,w,l);
}

int entry(u64 batch) {
    handle self=GetModuleHandleW(0);
    cls.proc=proc; cls.instance=self; cls.class_name=W("ComboParent");
    if (!RegisterClassW(&cls) || !InitCommonControlsEx(classes)) return 1;
    handle parent=CreateWindowExW(0,cls.class_name,0,0x90000000,0,0,320,180,0,0,self,0);
    if (!parent) return 2;
    box=CreateWindowExW(0,W("ComboBoxEx32"),0,0x50000042,0,0,240,90,parent,(handle)17,self,0);
    if (!box) return 3;
    handle combo=(handle)EX(6,0,0),edit=(handle)EX(7,0,0);
    if (!combo || !edit || combo==edit || GetParent(combo)!=box || !IsChild(box,edit) ||
        GetClassNameA(combo,name,16)!=8 || name[0]!='C' || name[5]!='B' ||
        GetClassNameA(edit,name,16)!=4 || name[0]!='E') return 4;
    if (EX(14,4,4) || EX(9,0,0)!=4 || EX(14,1,1)!=4 || EX(9,0,0)!=5 ||
        EX(14,1,0)!=5 || EX(9,0,0)!=4) return 5;
    handle list=ImageList_Create(2,2,32,1,1),image=CreateBitmap(2,2,1,32,pixels);
    if (!list || !image || ImageList_Add(list,image,0) || !DeleteObject(image) ||
        EX(2,0,list) || EX(3,0,0)!=(u64)list) return 6;
    row.mask=0x37; row.index=-1; row.text=label; row.indent=1; row.data=tag;
    if (EX(11,0,&row) || inserted!=1 || CB(0x146,0,0)!=1 ||
        SendMessageW(combo,0x146,0,0)!=1 || fail) return 7;
    label[0]='?'; row.text=out; row.index=0; row.capacity=3; out[3]=0xcccc;
    row.image=row.selected=row.indent=-2; row.data=0;
    if (!EX(13,0,&row) || out[0]!='A' || out[1]!=0x3a9 || out[2] || out[3]!=0xcccc ||
        row.data!=tag || row.image || row.selected || row.indent!=1) return 8;
    if (CB(0x14e,0,0) || CB(0x147,0,0) || CB(0x150,0,0)!=tag ||
        GetWindowTextW(box,out,32)!=3 || out[2]!='B' || GetWindowTextW(edit,out,32)!=3 ||
        selection || EX(10,0,0)) return 9;
    row.mask=5|32; row.index=-1; row.text=(u16*)-1; row.data=tag+1;
    if (EX(11,0,&row)!=1 || CB(0x146,0,0)!=2 || inserted!=2 || fail) return 10;
    row.index=1; row.mask=1; row.text=out; row.capacity=32;
    if (!EX(13,0,&row) || out[0]!='C' || out[7]!='k' || out[8] ||
        !EX(13,0,&row) || requests!=1 || fail) return 11;
    if (CB(0x14c,-1,W("call"))!=1 || CB(0x158,-1,W("CALLBACK"))!=1 ||
        CB(0x149,1,0)!=8 || CB(0x148,1,out)!=8 || out[7]!='k') return 12;
    row.mask=1|32; row.text=(u16*)W("New"); row.data=tag+2;
    if (!EX(12,0,&row) || CB(0x150,1,0)!=tag+2 || CB(0x14e,1,0)!=1 ||
        GetWindowTextW(edit,out,32)!=3 || out[0]!='N' || selection) return 13;
    SetFocus(edit);
    SendMessageW(edit,0xb1,0,-1);
    SendMessageW(edit,0x102,0x3c0,0);
    if (GetWindowTextW(box,out,32)!=1 || out[0]!=0x3c0 || out[1] ||
        !EX(10,0,0) || !edits || fail) return 14;
    if (CB(0x144,1,0)!=1 || deleted!=1 || removed!=tag+2 || (int)CB(0x144,1,0)!=-1 ||
        CB(0x146,0,0)!=1 || EX(13,0,&row)) return 15;
    if (CB(0x14e,0,0) || !InvalidateRect(box,0,1) || !UpdateWindow(box)) return 16;
    rect r;
    if (!GetClientRect(box,&r)) return 17;
    handle dc=GetDC(box);
    int red=0;
    for (int x=0;x<28;++x) red+=GetPixel(dc,x,r.bottom/2)==255;
    if (red!=2 || !ReleaseDC(box,dc)) return 18;
    row.index=-1; row.mask=1; row.text=(u16*)W("Draft");
    if (!EX(12,0,&row) || GetWindowTextW(edit,out,32)!=5 || out[0]!='D') return 19;
    if (!SetWindowTextW(box,W("Saved")) || GetWindowTextW(edit,out,32)!=5 || out[0]!='S') return 20;
    row.index=-1; row.mask=33; row.text=(u16*)W("Repeated");
    u32 loops=batch && batch<=2048 ? (u32)batch : 1;
    for (u32 i=0;i<loops;++i) {
        row.data=tag+3+i;
        if (EX(11,0,&row)!=1 || CB(0x150,1,0)!=row.data || CB(0x144,1,0)!=1 ||
            removed!=row.data || fail) return 21;
    }
    if (deleted!=(int)loops+1 || inserted!=(int)loops+2) return 22;
    row.index=-1; row.mask=33; row.text=(u16*)-1; row.data=tag+7;
    if (EX(11,0,&row)!=1) return 28;
    row.index=1; row.mask=1; row.text=out; row.capacity=32;
    remove_on_request=1;
    EX(13,0,&row);
    if (remove_on_request || CB(0x146,0,0)!=1 || CB(0x150,0,0)!=tag || fail) return 29;
    row.index=0x100000000ll;
    if (EX(13,0,&row) || (int)EX(11,0,&row)!=-1 || CB(0x146,0,0)!=1) return 30;
    CB(0x14e,-1,0); CB(0x100,0x28,0);
    if (CB(0x147,0,0) || selection!=1 || CB(0x14b,0,0) ||
        CB(0x146,0,0) || (int)CB(0x147,0,0)!=-1) return 31;
    if (!DestroyWindow(edit) || EX(7,0,0) || !DestroyWindow(combo) || EX(6,0,0)) return 32;
    if (!DestroyWindow(box) || IsWindow(edit) || IsWindow(combo) || !ImageList_Destroy(list)) return 23;

    box=CreateWindowExW(0,W("ComboBoxEx32"),0,0x50000003,0,0,200,80,parent,(handle)17,self,0);
    if (!box || !EX(6,0,0) || EX(7,0,0)) return 24;
    handle plain=CreateWindowExW(0,W("ComboBox"),0,0x50000003,0,0,160,40,parent,(handle)18,self,0);
    if (!plain || SendMessageW(plain,0x143,0,(u64)W("plain")) ||
        SendMessageW(plain,0x146,0,0)!=1 || SendMessageW(plain,0x14e,0,0) ||
        GetWindowTextW(plain,out,32)!=5 || out[0]!='p' || out[4]!='n') return 25;
    if (!DestroyWindow(parent) || IsWindow(box) || IsWindow(plain) || fail ||
        !UnregisterClassW(cls.class_name,self)) return 26;
    return PRINT("GUI combo boxes OK\n") ? 0 : 27;
}
