// Popup menus run a modal loop with no host input. The event script names
// the private menu class "#32768" to choose a command or dismiss the menu.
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
    void* text;
    u32 count;
    handle bitmap;
} item;
typedef struct {
    u32 size,mask,style,max_height;
    handle background;
    u32 help;
    u64 data;
} menu_info;
typedef struct { handle window; u32 id; u64 w,l; u32 time; int x,y; u32 reserved; } message;
_Static_assert(sizeof(item) == 80 && sizeof(menu_info) == 40, "Win64 menu records");

IMPORT u16 RegisterClassW(const window_class*);
IMPORT handle CreateWindowExW(u32,const u16*,const u16*,u32,int,int,int,int,handle,handle,handle,handle);
IMPORT int DestroyWindow(handle);
IMPORT u64 DefWindowProcW(handle,u32,u64,u64);
IMPORT int PeekMessageW(message*,handle,u32,u32,u32);
IMPORT u64 DispatchMessageW(const message*);
IMPORT handle CreatePopupMenu(void);
IMPORT int DestroyMenu(handle);
IMPORT int AppendMenuW(handle,u32,u64,const u16*);
IMPORT int AppendMenuA(handle,u32,u64,const char*);
IMPORT int EnableMenuItem(handle,u32,u32);
IMPORT u32 GetMenuState(handle,u32,u32);
IMPORT int GetMenuStringA(handle,u32,char*,int,u32);
IMPORT int GetMenuItemInfoA(handle,u32,int,item*);
IMPORT int SetMenuItemInfoA(handle,u32,int,const item*);
IMPORT int ModifyMenuA(handle,u32,u32,u64,const char*);
IMPORT int GetMenuStringW(handle,u32,u16*,int,u32);
IMPORT int SetMenuDefaultItem(handle,u32,u32);
IMPORT u32 GetMenuDefaultItem(handle,u32,u32);
IMPORT int SetMenuInfo(handle,const menu_info*);
IMPORT int GetMenuInfo(handle,menu_info*);
IMPORT u32 GetMenuCheckMarkDimensions(void);
IMPORT int TrackPopupMenu(handle,u32,int,int,int,handle,const void*);
IMPORT int TrackPopupMenuEx(handle,u32,int,int,handle,const void*);
IMPORT int EndMenu(void);

enum { RETURNCMD = 0x100, NONOTIFY = 0x80, POPUP = 0x10, GRAYED = 1, BY_POSITION = 0x400 };
static window_class cls;
static u32 commands[8], menu_commands, enter, exits, inits, uninit, selects;
static u64 last_menu, last_position;

static u64 proc(handle h, u32 id, u64 w, u64 l) {
    switch (id) {
    case 0x111: if (!l && (w >> 16) == 0 && (w & 0xffff) >= 300 && (w & 0xffff) < 308) ++commands[w - 300]; return 0;
    case 0x126: ++menu_commands; last_position = w; last_menu = l; return 0;
    case 0x211: enter += w == 1; return 0;
    case 0x212: exits += w == 1; return 0;
    case 0x117: ++inits; return 0;
    case 0x125: ++uninit; return 0;
    case 0x11f: ++selects; return 0;
    }
    return DefWindowProcW(h,id,w,l);
}

static void pump(void) {
    message m;
    while (PeekMessageW(&m,0,0,0,1)) DispatchMessageW(&m);
}

int entry(void) {
    cls.proc = proc;
    cls.instance = GetModuleHandleW(0);
    cls.class_name = W("PopupOwner");
    if (!RegisterClassW(&cls)) return 1;
    handle win = CreateWindowExW(0,cls.class_name,W("popup"),0x00cf0000,0,0,200,120,0,0,cls.instance,0);
    handle menu = CreatePopupMenu(), sub = CreatePopupMenu(), bypos = CreatePopupMenu();
    if (!win || !menu || !sub || !bypos) return 2;
    if (!AppendMenuW(menu,0,201,W("One")) || !AppendMenuW(menu,0,202,W("Two")) ||
        !AppendMenuW(menu,GRAYED,203,W("Off")) || !AppendMenuW(sub,0,301,W("Deep")) ||
        !AppendMenuW(menu,POPUP,(u64)sub,W("More")) || !AppendMenuA(bypos,0,401,"\xce\xa9 A") ||
        !AppendMenuW(bypos,0,402,W("B"))) return 3;

    // MFS_DEFAULT is exclusive within a menu and follows the GMDI flags.
    if (GetMenuDefaultItem(menu,0,0) != (u32)-1 || !SetMenuDefaultItem(menu,202,0) ||
        GetMenuDefaultItem(menu,0,0) != 202 || GetMenuDefaultItem(menu,1,0) != 1 ||
        !(GetMenuState(menu,202,0) & 0x1000) || !SetMenuDefaultItem(menu,0,1) ||
        (GetMenuState(menu,202,0) & 0x1000) || GetMenuDefaultItem(menu,0,0) != 201 ||
        SetMenuDefaultItem(menu,999,0) || !SetMenuDefaultItem(menu,2,1) ||
        GetMenuDefaultItem(menu,0,0) != (u32)-1 || GetMenuDefaultItem(menu,0,1) != 203 ||
        !SetMenuDefaultItem(menu,(u32)-1,0) || GetMenuDefaultItem(menu,1,1) != (u32)-1) return 4;

    // MENUINFO round trip, including MIM_APPLYTOSUBMENUS.
    menu_info info = {sizeof(info), 0x80000018u, 0x08000000u, 0, 0, 0, 0x1234};
    menu_info bad = {sizeof(info) - 1, 0x10};
    if (SetMenuInfo(bypos,&bad) || !SetMenuInfo(bypos,&info)) return 5;
    menu_info back = {sizeof(back), 0x18};
    if (!GetMenuInfo(bypos,&back) || back.style != 0x08000000u || back.data != 0x1234) return 6;
    back.style = 0; back.mask = 0x10;
    if (!GetMenuInfo(menu,&back) || back.style) return 7;

    // ANSI text is UTF-8 in this ACP and round-trips through Unicode items.
    char narrow[16];
    u16 wide[8];
    if (GetMenuStringA(bypos,401,narrow,16,0) != 4 || narrow[0] != '\xce' || narrow[3] != 'A' ||
        GetMenuStringW(bypos,401,wide,8,0) != 3 || wide[0] != 0x3a9) return 8;
    item ia = {sizeof(ia), 0x40};
    ia.text = narrow; ia.count = 16;
    if (!GetMenuItemInfoA(bypos,402,0,&ia) || ia.count != 1 || narrow[0] != 'B') return 9;
    ia.text = "Bee"; ia.mask = 0x40;
    if (!SetMenuItemInfoA(bypos,402,0,&ia) || GetMenuStringW(bypos,402,wide,8,0) != 3 ||
        !ModifyMenuA(bypos,1,BY_POSITION,402,"Be") || GetMenuStringW(bypos,402,wide,8,0) != 2) return 10;
    if ((GetMenuCheckMarkDimensions() & 0xffff) != 15) return 11;

    // Scripted selection with TPM_RETURNCMD, an explicit close, a posted
    // WM_COMMAND from a nested popup and WM_MENUCOMMAND by position.
    if (TrackPopupMenu(menu,RETURNCMD,10,10,0,win,0) != 201) return 12;
    if (enter != 1 || exits != 1 || inits != 1 || uninit != 1 || selects != 2) return 13;
    if (TrackPopupMenuEx(menu,RETURNCMD|NONOTIFY,10,10,win,0) != 0 || enter != 1) return 14;
    if (TrackPopupMenu(menu,0,10,10,0,win,0) != 1 || commands[1]) return 15;
    pump();
    if (commands[1] != 1) return 16;
    if (TrackPopupMenuEx(bypos,0,0,0,win,0) != 1) return 17;
    pump();
    if (menu_commands != 1 || last_position != 1 || last_menu != (u64)bypos) return 18;
    // With the script exhausted, the menu is dismissed as if clicked away.
    if (TrackPopupMenu(menu,RETURNCMD,0,0,0,win,0) != 0) return 19;
    if (TrackPopupMenu((handle)0x1234,RETURNCMD,0,0,0,win,0) || GetLastError() != 1401) return 20;
    if (TrackPopupMenu(menu,RETURNCMD,0,0,0,(handle)0x1234,0) || GetLastError() != 1400) return 21;
    if (!EndMenu() || !DestroyMenu(menu) || !DestroyMenu(bypos) || !DestroyWindow(win)) return 22;
    return PRINT("GUI popup menus OK\n") ? 0 : 23;
}
