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
    u32 size,mask,type,state,id;
    handle submenu,checked,unchecked;
    u64 data;
    u16* text;
    u32 count;
    handle bitmap;
} item;
typedef struct { u8 flags,pad; u16 key,command; } accel;
typedef struct { handle window; u32 id; u64 w,l; u32 time; int x,y; u32 reserved; } message;
_Static_assert(sizeof(item) == 80 && sizeof(accel) == 6 && sizeof(message) == 48, "Win64 menu records");

IMPORT handle LoadMenuW(handle,const u16*);
IMPORT handle CreateMenu(void);
IMPORT handle CreatePopupMenu(void);
IMPORT int IsMenu(handle);
IMPORT int DestroyMenu(handle);
IMPORT int GetMenuItemCount(handle);
IMPORT u32 GetMenuItemID(handle,int);
IMPORT handle GetSubMenu(handle,int);
IMPORT u32 GetMenuState(handle,u32,u32);
IMPORT int GetMenuStringW(handle,u32,u16*,int,u32);
IMPORT int AppendMenuW(handle,u32,u64,const u16*);
IMPORT int AppendMenuA(handle,u32,u64,const char*);
IMPORT int InsertMenuW(handle,u32,u32,u64,const u16*);
IMPORT int ModifyMenuW(handle,u32,u32,u64,const u16*);
IMPORT int DeleteMenu(handle,u32,u32);
IMPORT int RemoveMenu(handle,u32,u32);
IMPORT u32 CheckMenuItem(handle,u32,u32);
IMPORT int CheckMenuRadioItem(handle,u32,u32,u32,u32);
IMPORT int EnableMenuItem(handle,u32,u32);
IMPORT int InsertMenuItemW(handle,u32,int,const item*);
IMPORT int SetMenuItemInfoW(handle,u32,int,const item*);
IMPORT int GetMenuItemInfoW(handle,u32,int,item*);
IMPORT u16 RegisterClassW(const window_class*);
IMPORT int UnregisterClassW(const u16*,handle);
IMPORT handle CreateWindowExW(u32,const u16*,const u16*,u32,int,int,int,int,handle,handle,handle,handle);
IMPORT int DestroyWindow(handle);
IMPORT u64 DefWindowProcW(handle,u32,u64,u64);
IMPORT handle GetMenu(handle);
IMPORT int SetMenu(handle,handle);
IMPORT int DrawMenuBar(handle);
IMPORT handle CreateAcceleratorTableW(const accel*,int);
IMPORT int DestroyAcceleratorTable(handle);
IMPORT int TranslateAcceleratorW(handle,handle,const message*);
enum { BY_POSITION = 0x400, POPUP = 16, CHECKED = 8, GRAY = 1 };
#define ID(n) ((const u16*)(u64)(n))

static u16 text[64];
static item info;
static window_class cls;
static u32 commands;
static message key;
static const accel shortcut = {1,0,'S',101};

static u64 proc(handle h, u32 id, u64 w, u64 l) {
    if (id == 0x111 && w == 0x10065 && !l) { ++commands; return 0; }
    return DefWindowProcW(h,id,w,l);
}

int entry(void) {
    handle self = GetModuleHandleW(0);
    if (LoadMenuW(self,ID(9)) || LoadMenuW(self,ID(99))) return 1;
    handle main = LoadMenuW(self,ID(7)), ext = LoadMenuW(self,ID(8));
    if (!IsMenu(main) || !IsMenu(ext) || GetMenuItemCount(main) != 2 || GetMenuItemCount(ext) != 1)
        return 2;
    handle file = GetSubMenu(main,0), view = GetSubMenu(ext,0);
    if (!file || !view || GetMenuItemCount(file) != 2 || GetMenuItemID(main,0) != (u32)-1 ||
        GetMenuItemID(file,0) != 101 || GetMenuItemID(main,1) != 103) return 3;
    if (GetMenuStringW(main,101,text,64,0) != 5 || text[0] != '&' || text[4] != 'e' ||
        GetMenuState(main,0,BY_POSITION) != 0x210) return 4;
    if (GetMenuStringW(view,0,text,64,BY_POSITION) != 6 || text[5] != 0x03a9 ||
        !(GetMenuState(view,902,0) & CHECKED)) return 5;
    if (!DestroyMenu(ext) || IsMenu(view)) return 6;
    if (EnableMenuItem(main,101,GRAY) || !(GetMenuState(file,101,0) & GRAY) ||
        !(EnableMenuItem(main,101,0) & GRAY)) return 7;
    if (CheckMenuItem(file,101,CHECKED) || CheckMenuItem(main,101,0) != CHECKED) return 8;
    handle items = CreatePopupMenu();
    if (!AppendMenuA(items,0,500,"first") || !AppendMenuW(items,0,501,W("second")) ||
        !InsertMenuW(items,1,BY_POSITION,502,W("middle")) || GetMenuItemID(items,1) != 502) return 9;
    if (!CheckMenuRadioItem(items,0,2,1,BY_POSITION) || !(GetMenuState(items,502,0) & CHECKED) ||
        GetMenuState(items,501,0) & CHECKED) return 10;
    info.size = sizeof(info);
    info.mask = 0x62; // MIIM_ID | MIIM_DATA | MIIM_STRING
    info.id = 503;
    info.data = 0xabcdef0123456789ull;
    info.text = (u16*)W("Unicode Ω");
    if (!InsertMenuItemW(items,(u32)-1,1,&info) || GetMenuItemCount(items) != 4) return 11;
    info.text = 0; info.data = 0; info.id = 0;
    if (!GetMenuItemInfoW(items,503,0,&info) || info.id != 503 || info.count != 9 ||
        info.data != 0xabcdef0123456789ull) return 12;
    info.text = text; info.count = 4;
    if (!GetMenuItemInfoW(items,503,0,&info) || info.count != 3 || text[0] != 'U' || text[3]) return 13;
    info.mask = 0x40; info.text = (u16*)W("renamed");
    if (!SetMenuItemInfoW(items,503,0,&info) || GetMenuStringW(items,503,0,0,0) != 7) return 14;
    if (!ModifyMenuW(items,500,0,504,W("A")) || !DeleteMenu(items,504,0) || GetMenuItemCount(items) != 3)
        return 15;
    handle aux = CreateMenu();
    if (!AppendMenuW(aux,POPUP,(u64)items,W("Tools")) || AppendMenuW(items,POPUP,(u64)aux,W("cycle")))
        return 16;
    if (!RemoveMenu(aux,0,BY_POSITION) || !DestroyMenu(aux) || !IsMenu(items)) return 17;
    if (!AppendMenuW(main,POPUP,(u64)items,W("Tools"))) return 18;
    cls.proc = proc;
    cls.instance = self;
    cls.class_name = W("TransmuteMenuHost");
    if (!RegisterClassW(&cls)) return 19;
    handle frame = CreateWindowExW(0,cls.class_name,W("Editor"),0x80000000,0,0,200,80,0,0,self,0);
    if (!frame || !SetMenu(frame,main) || GetMenu(frame) != main || !DrawMenuBar(frame)) return 20;
    handle keys = CreateAcceleratorTableW(&shortcut,1);
    key.window = frame;
    key.id = 0x100;
    key.w = 'S';
    if (!keys || !TranslateAcceleratorW(frame,keys,&key) || commands != 1) return 21;
    key.w = 'Q';
    if (TranslateAcceleratorW(frame,keys,&key) || !DestroyAcceleratorTable(keys)) return 22;
    if (!DestroyWindow(frame) || IsMenu(main) || IsMenu(file) || IsMenu(items)) return 23;
    if (!UnregisterClassW(cls.class_name,self)) return 24;
    // The parser and command lookup bound nesting at 64 levels. Attaching
    // a prebuilt tree must preserve that bound even when built bottom-up.
    handle tree = CreatePopupMenu();
    if (!tree || !AppendMenuW(tree,0,610,W("Leaf"))) return 26;
    for (int i=1;i<64;++i) {
        handle parent=CreatePopupMenu();
        if (!parent || !AppendMenuW(parent,POPUP,(u64)tree,W("Branch"))) return 27;
        tree=parent;
    }
    handle overflow=CreateMenu();
    if (!overflow || AppendMenuW(overflow,POPUP,(u64)tree,W("Overflow")) ||
        GetMenuItemCount(overflow) || GetMenuStringW(tree,610,text,64,0)!=4 ||
        !DestroyMenu(overflow) || !DestroyMenu(tree)) return 28;
    return PRINT("GUI menus, commands and resources OK\n") ? 0 : 25;
}
