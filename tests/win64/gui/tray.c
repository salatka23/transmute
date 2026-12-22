// A program that lives in the notification area. The event script right-
// clicks its icon, chooses Exit from the popup menu and closes a window it
// names by title. Checks what Shell_NotifyIcon posts per icon version.
#include "api.h"

typedef u64 (*wndproc)(handle,u32,u64,u64);
typedef struct {
    u32 style; wndproc proc; int class_extra, window_extra;
    handle instance, icon, cursor, background; const void *menu_name, *class_name;
} window_class;
typedef struct { handle window; u32 id, pad; u64 w, l; u32 time; int x, y, tail; } message;
typedef struct {
    u32 size, pad; handle window; u32 id, flags, callback, pad2; handle icon;
    u16 tip[128]; u32 state, state_mask; u16 info[256]; u32 version; u16 title[64]; u32 info_flags;
    u8 guid[16]; handle balloon;
} notify_data;
_Static_assert(sizeof(notify_data) == 976, "Win64 NOTIFYICONDATAW");

IMPORT u16 RegisterClassW(const window_class*);
IMPORT handle CreateWindowExW(u32,const u16*,const u16*,u32,int,int,int,int,handle,handle,handle,handle);
IMPORT int DestroyWindow(handle);
IMPORT u64 DefWindowProcW(handle,u32,u64,u64);
IMPORT int GetMessageW(message*,handle,u32,u32);
IMPORT u64 DispatchMessageW(const message*);
IMPORT void PostQuitMessage(int);
IMPORT handle CreatePopupMenu(void);
IMPORT int AppendMenuW(handle,u32,u64,const u16*);
IMPORT int TrackPopupMenu(handle,u32,int,int,int,handle,const void*);
IMPORT int DestroyMenu(handle);
IMPORT int Shell_NotifyIconW(u32,notify_data*);

enum { TRAY = 0x8001, CLOSE = 0x10, RETURNCMD = 0x100, NIM_ADD = 0, NIM_MODIFY = 1, NIM_DELETE = 2,
       NIM_SETVERSION = 4, NIF_MESSAGE = 1 };

static handle hidden, shown;
static u32 events[16], count, chosen, closed;
static u64 last_w;

static u64 __stdcall proc(handle w, u32 id, u64 wp, u64 lp) {
    if (id == TRAY) {
        if (count < 16) events[count++] = (u32)lp;
        last_w = wp;
        if ((lp & 0xffff) == 0x7b) { // WM_CONTEXTMENU
            handle menu = CreatePopupMenu();
            AppendMenuW(menu, 0, 41, L"&Open");
            AppendMenuW(menu, 0, 42, L"E&xit");
            chosen = (u32)TrackPopupMenu(menu, RETURNCMD, 0, 0, 0, w, 0);
            DestroyMenu(menu);
        }
        return 0;
    }
    if (id == CLOSE && w == shown) { ++closed; PostQuitMessage(0); return 0; }
    return DefWindowProcW(w, id, wp, lp);
}

static int run(void) {
    window_class wc = {0};
    wc.proc = proc;
    wc.class_name = L"tray fixture";
    if (!RegisterClassW(&wc)) return 1;
    hidden = CreateWindowExW(0, L"tray fixture", L"Hidden owner", 0, 0, 0, 10, 10, 0, 0, 0, 0);
    // The oldest visible window is not the one the script names.
    handle other = CreateWindowExW(0, L"tray fixture", L"Other", 0x10cf0000, 0, 0, 200, 100, 0, 0, 0, 0);
    shown = CreateWindowExW(0, L"tray fixture", L"Main window", 0x10cf0000, 0, 0, 200, 100, 0, 0, 0, 0);
    if (!hidden || !other || !shown) return 2;

    static notify_data d;
    d.size = sizeof d;
    d.window = hidden;
    d.id = 7;
    d.flags = NIF_MESSAGE;
    d.callback = TRAY;
    if (Shell_NotifyIconW(NIM_MODIFY, &d) || Shell_NotifyIconW(NIM_DELETE, &d)) return 3; // no such icon
    if (!Shell_NotifyIconW(NIM_ADD, &d) || Shell_NotifyIconW(NIM_ADD, &d)) return 4;      // added once
    message m;
    // First click of the script: an icon with the original behaviour.
    while (count < 2 && GetMessageW(&m, 0, 0, 0) > 0) DispatchMessageW(&m);
    if (events[0] != 0x201 || events[1] != 0x202 || last_w != 7) return 5; // WM_LBUTTONDOWN, WM_LBUTTONUP
    d.version = 5;
    if (Shell_NotifyIconW(NIM_SETVERSION, &d)) return 6;
    d.version = 4;
    if (!Shell_NotifyIconW(NIM_SETVERSION, &d)) return 7;
    count = 0;
    while (GetMessageW(&m, 0, 0, 0) > 0) DispatchMessageW(&m);
    // Version 4: the identifier moves to the high word of lParam.
    if (count != 3 || events[0] != 0x70204 || events[1] != 0x70205 || events[2] != 0x7007b) return 8;
    if (chosen != 42 || closed != 1) return 9;
    if (!Shell_NotifyIconW(NIM_DELETE, &d) || Shell_NotifyIconW(NIM_DELETE, &d)) return 10;
    // The icon of a destroyed window is gone.
    if (!Shell_NotifyIconW(NIM_ADD, &d) || !DestroyWindow(hidden) || Shell_NotifyIconW(NIM_MODIFY, &d)) return 11;
    return 0;
}

int entry(void) {
    const int code = run();
    if (code) return code;
    return PRINT("GUI notification icons OK\n") ? 0 : 99;
}
