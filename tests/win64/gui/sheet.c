#include "api.h"

// A program whose only window is a dialog box: it stays open until the user
// closes it. In it, a property sheet and a toolbar worked with the mouse.
typedef struct { int left,top,right,bottom; } rect;
typedef struct { handle hwnd; u64 id; int code; u32 pad; } header;
typedef u64 (*dlgproc)(handle,u32,u64,u64);
typedef struct {
    u32 size,flags;
    handle instance;
    const void* source;
    const u16 *icon, *title;
    dlgproc proc;
    u64 data;
    void *callback, *reference;
    const u16 *heading, *subheading;
    handle context, picture;
} page;
_Static_assert(sizeof(page) == 104, "Win64 PROPSHEETPAGEW");
typedef struct {
    u32 size,flags;
    handle parent,instance;
    const u16 *icon, *caption;
    u32 count,pad;
    u64 start;
    const page* pages;
    void* callback;
    handle watermark,palette,banner;
} sheet;
_Static_assert(sizeof(sheet) == 96, "Win64 PROPSHEETHEADERW");
typedef struct { int image,command; u8 state,style,reserved[6]; u64 data,text; } button;

IMPORT u64 DialogBoxIndirectParamW(handle,const void*,handle,dlgproc,u64);
IMPORT int EndDialog(handle,u64);
IMPORT handle GetParent(handle);
IMPORT handle CreateWindowExW(u32,const u16*,const u16*,u32,int,int,int,int,handle,handle,handle,handle);
IMPORT int DestroyWindow(handle);
IMPORT int PostMessageW(handle,u32,u64,u64);
IMPORT u64 SendMessageW(handle,u32,u64,u64);
IMPORT int InitCommonControlsEx(const void*);
IMPORT u64 PropertySheetW(const sheet*);

enum { WORK=0x8001, CLICK_TAB=0x8002, PRESS_OK=0x8003 };
static handle self;
static u32 failure;
static char order[16];
static int steps;
static u32 commands[8], drops, hot, clicks;

static void note(char what) { if (steps < 15) order[steps++] = what; }
static u64 at(int x,int y) { return (u32)(x & 0xffff) | (u32)y << 16; }
static void press(handle h,rect r) {
    const u64 where = at((r.left+r.right)/2,(r.top+r.bottom)/2);
    SendMessageW(h,0x200,0,where);
    SendMessageW(h,0x201,1,where);
    SendMessageW(h,0x202,0,where);
}

// DLGTEMPLATE without controls: style, extended style, count, x, y, width,
// height, menu, class, title.
static const u16 __attribute__((aligned(4))) blank[] = {0,0x90c8, 0,0, 0, 10,10,180,90, 0,0,'M','a','i','n',0};
static const u16 __attribute__((aligned(4))) first[] = {0,0x5000, 0,0, 0, 0,0,120,60, 0,0,'O','n','e',0};
static const u16 __attribute__((aligned(4))) second[] = {0,0x5000, 0,0, 0, 0,0,140,50, 0,0,'T','w','o',0};

static u64 page_proc(handle h,u32 id,u64 w,u64 l) {
    static handle one;
    (void)w;
    if (id == 0x110) { // WM_INITDIALOG
        const page* p = (const page*)l;
        note(p->data == 1 ? 'a' : 'b');
        if (p->data == 1) one = h;
        return 1;
    }
    if (id == 0x4e) {
        const int code = ((const header*)l)->code;
        if (code == -200) { // PSN_SETACTIVE
            note(h == one ? '1' : '2');
            PostMessageW(h,h == one ? CLICK_TAB : PRESS_OK,0,0);
        } else if (code == -201) note(h == one ? 'k' : 'l'); // PSN_KILLACTIVE
        else if (code == -202) note(h == one ? 'A' : 'B');   // PSN_APPLY
        return 0;
    }
    if (id == CLICK_TAB) { // the user goes to the second page
        handle tabs = (handle)SendMessageW(GetParent(h),0x474,0,0); // PSM_GETTABCONTROL
        rect r;
        if (!tabs || SendMessageW(tabs,0x1304,0,0) != 2 || SendMessageW(tabs,0x130b,0,0) ||
            !SendMessageW(tabs,0x130a,1,(u64)&r)) failure = 1;
        else press(tabs,r);
        if (SendMessageW(tabs,0x130b,0,0) != 1) failure = 2;
    }
    if (id == PRESS_OK) {
        SendMessageW(GetParent(h),0x468,(u64)h,0); // PSM_CHANGED
        SendMessageW(GetParent(h),0x471,3,0);      // PSM_PRESSBUTTON(PSBTN_OK)
    }
    return 0;
}

static int properties(handle owner) {
    static const page pages[] = {
        {sizeof(page),1,0,first,0,0,page_proc,1,0,0,0,0,0,0}, // PSP_DLGINDIRECT
        {sizeof(page),1,0,second,0,0,page_proc,2,0,0,0,0,0,0},
    };
    const sheet s = {sizeof(sheet),8,owner,self,0,W("Properties"),2,0,0,pages,0,0,0,0}; // PSH_PROPSHEETPAGE
    const u64 result = PropertySheetW(&s);
    if (failure) return (int)failure;
    if ((long long)result <= 0) return 3;
    static const char expected[] = "a1kb2lAB";
    for (int i = 0; i < 8; ++i) if (order[i] != expected[i]) return 10+i;
    return steps == 8 ? 0 : 4;
}

static int tools(handle owner) {
    static const button buttons[] = {
        {-2,1,4,0x00,{0},0,(u64)-1}, {-2,2,4,0x06,{0},0,(u64)-1}, {-2,3,5,0x06,{0},0,(u64)-1}, {0,0,4,1,{0},0,(u64)-1},
        {-2,4,4,0x02,{0},0,(u64)-1}, {-2,5,0,0x00,{0},0,(u64)-1}, {-2,6,4,0x08,{0},0,(u64)-1},
    };
    handle bar = CreateWindowExW(0,W("ToolbarWindow32"),0,0x50000800,0,0,0,0,owner,(handle)77,self,0); // TBSTYLE_FLAT
    if (!bar) return 20;
    SendMessageW(bar,0x41e,sizeof(button),0);
    if (!SendMessageW(bar,0x444,7,(u64)buttons) || SendMessageW(bar,0x43a,0,0) != (22u<<16|23u)) return 21;
    rect r;
    for (int i = 0; i < 7; ++i) {
        if (!SendMessageW(bar,0x41d,(u64)i,(u64)&r) || r.right <= r.left) return 22;
        press(bar,r);
    }
    // One of a group is down; a check button toggles; a disabled button and
    // a separator do nothing; the menu button only asks for its menu.
    if (commands[1] != 1 || commands[2] != 1 || commands[3] != 1 || commands[4] != 1 || commands[5] || commands[6] ||
        commands[0] || drops != 6) return 23;
    if (SendMessageW(bar,0x40a,2,0) || SendMessageW(bar,0x40a,3,0) != 1 || SendMessageW(bar,0x40a,4,0) != 1) return 24;
    if (!SendMessageW(bar,0x41d,4,(u64)&r)) return 25;
    press(bar,r);
    if (SendMessageW(bar,0x40a,4,0) || commands[4] != 2) return 26;
    if (SendMessageW(bar,0x447,0,0) != 4 || !hot || clicks < 6) return 27;
    // Leaving the button before the release cancels the click.
    SendMessageW(bar,0x201,1,at((r.left+r.right)/2,(r.top+r.bottom)/2));
    if (SendMessageW(bar,0x40b,4,0) != 1) return 28; // TB_ISBUTTONPRESSED
    SendMessageW(bar,0x200,1,at(r.right+300,r.top));
    if (SendMessageW(bar,0x40b,4,0)) return 29;
    SendMessageW(bar,0x202,0,at(r.right+300,r.top));
    if (commands[4] != 2) return 30;
    return DestroyWindow(bar) ? 0 : 31;
}

static u64 main_proc(handle h,u32 id,u64 w,u64 l) {
    if (id == 0x110) { PostMessageW(h,WORK,0,0); return 1; }
    if (id == WORK) {
        int result = properties(h);
        if (!result) result = tools(h);
        if (result) EndDialog(h,(u64)result);
        return 1; // now the dialog waits for the user
    }
    if (id == 0x111 && l && (w & 0xffff) < 8) { ++commands[w & 0xffff]; return 1; }
    if (id == 0x4e) {
        const header* n = (const header*)l;
        if (n->id == 77 && n->code == -710) drops += *(const int*)(n+1); // TBN_DROPDOWN
        if (n->id == 77 && n->code == -713) ++hot;                      // TBN_HOTITEMCHANGE
        if (n->id == 77 && n->code == -2) ++clicks;                     // NM_CLICK
        return 0;
    }
    if (id == 0x10) { EndDialog(h,100); return 1; }
    return 0;
}

int entry(void) {
    static const u32 classes[] = {8,0xffff};
    self = GetModuleHandleW(0);
    if (!InitCommonControlsEx(classes)) return 1;
    const u64 result = DialogBoxIndirectParamW(self,blank,0,main_proc,0);
    if (result != 100) return (int)result ? (int)result : 99;
    return PRINT("dialog programs OK\n") ? 0 : 98;
}
