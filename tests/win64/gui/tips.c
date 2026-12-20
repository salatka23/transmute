#include "api.h"

typedef struct { int left,top,right,bottom; } rect;
typedef struct { u32 size,flags; handle window; u64 id; rect area; handle instance;
                 const u16* text; u64 data; void* reserved; } tool;
_Static_assert(sizeof(tool)==72,"Win64 TOOLINFOW");
IMPORT int InitCommonControlsEx(const u32*);
IMPORT handle CreateWindowExW(u32,const u16*,const u16*,u32,int,int,int,int,handle,handle,handle,handle);
IMPORT int DestroyWindow(handle);
IMPORT int IsWindow(handle);
IMPORT u64 SendMessageW(handle,u32,u64,u64);
IMPORT int UpdateWindow(handle);

static const u32 classes[]={8,8};
static u16 label[]={'T','a','b',' ',0x03a9,0};
static u16 text[80];

int entry(void) {
    handle self=GetModuleHandleW(0);
    if (!InitCommonControlsEx(classes)) return 1;
    handle frame=CreateWindowExW(0,W("Static"),W("Frame"),0x80000000,0,0,300,120,0,0,self,0);
    handle tabs=CreateWindowExW(0,W("SysTabControl32"),W("Tabs"),0x5600a000,0,0,240,28,frame,(handle)7,self,0);
    handle tips=CreateWindowExW(0,W("tooltips_class32"),0,3,0,0,150,35,frame,0,self,0);
    if (!frame || !tabs || !tips) return 2;
    SendMessageW(tabs,0x132e,(u64)tips,0);
    if (SendMessageW(tabs,0x132d,0,0) != (u64)tips) return 3;
    tool item={72,0x20,tabs,0x1234567887654321ull,{0,0,40,22},0,label,0xabcdef012345ull,0};
    if (!SendMessageW(tips,0x432,0,(u64)&item) || SendMessageW(tips,0x40d,0,0)!=1) return 4;
    label[0]='X';
    item.text=text;
    item.data=0;
    if (!SendMessageW(tips,0x435,0,(u64)&item) || text[0]!='T' || text[4]!=0x03a9 || text[5] ||
        item.data!=0xabcdef012345ull) return 5;
    item.text=W("Updated");
    SendMessageW(tips,0x439,0,(u64)&item);
    item.text=text;
    SendMessageW(tips,0x438,80,(u64)&item);
    if (text[0]!='U' || text[6]!='d' || text[7]) return 6;
    SendMessageW(tips,0x403,3,240);
    if (SendMessageW(tips,0x415,3,0)!=240 || (int)SendMessageW(tips,0x418,0,200)!=-1 ||
        SendMessageW(tips,0x419,0,0)!=200) return 7;
    rect r={3,4,5,6};
    SendMessageW(tips,0x41a,0,(u64)&r);
    r.right=0;
    SendMessageW(tips,0x41b,0,(u64)&r);
    if (r.right!=5 || !SendMessageW(tips,0x41e,0,(u64)&item)) return 8;
    SendMessageW(tips,0x411,1,(u64)&item);
    if (!SendMessageW(tips,0x43b,0,0) || !UpdateWindow(tips)) return 9;
    SendMessageW(tips,0x41c,0,0);
    if (SendMessageW(tips,0x43b,0,0)) return 10;
    SendMessageW(tips,0x433,0,(u64)&item);
    if (SendMessageW(tips,0x40d,0,0) || SendMessageW(tips,0x435,0,(u64)&item)) return 11;
    if (!DestroyWindow(frame) || IsWindow(tips) || IsWindow(tabs)) return 12;
    return PRINT("GUI tab tooltips OK\n") ? 0 : 13;
}
