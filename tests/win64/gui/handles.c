// USER and GDI handles over a long run: far more objects are created and
// destroyed than there are handles, stale handles do not name new objects,
// nothing leaks, the order of hooks and sibling controls follows creation
// (not handle values), and running out of handles is a reported failure.
#include "api.h"

typedef u64 (*wndproc)(handle,u32,u64,u64);
typedef struct {
    u32 style; wndproc proc; int class_extra, window_extra;
    handle instance, icon, cursor, background; const u16 *menu_name, *class_name;
} window_class;
typedef struct { handle dc; int erase; int area[4]; int restore, update; u8 reserved[32]; } paint_info;

IMPORT u16 RegisterClassW(const window_class*);
IMPORT handle CreateWindowExW(u32,const u16*,const u16*,u32,int,int,int,int,handle,handle,handle,handle);
IMPORT int DestroyWindow(handle);
IMPORT int IsWindow(handle);
IMPORT u64 DefWindowProcW(handle,u32,u64,u64);
IMPORT u64 SendMessageW(handle,u32,u64,u64);
IMPORT int InvalidateRect(handle,const void*,int);
IMPORT int UpdateWindow(handle);
IMPORT handle BeginPaint(handle,paint_info*);
IMPORT int EndPaint(handle,const paint_info*);
IMPORT handle GetDC(handle);
IMPORT int ReleaseDC(handle,handle);
IMPORT handle SetWindowsHookExW(int,u64 (*)(int,u64,u64),handle,u32);
IMPORT int UnhookWindowsHookEx(handle);
IMPORT u64 CallNextHookEx(handle,int,u64,u64);
IMPORT handle GetNextDlgTabItem(handle,handle,int);
IMPORT handle CreatePopupMenu(void);
IMPORT int DestroyMenu(handle);
IMPORT int IsMenu(handle);
IMPORT u32 GetGuiResources(handle,u32);
IMPORT handle CreateSolidBrush(u32);
IMPORT handle CreatePen(int,int,u32);
IMPORT handle CreateRectRgn(int,int,int,int);
IMPORT handle CreateCompatibleDC(handle);
IMPORT int DeleteDC(handle);
IMPORT int DeleteObject(handle);
IMPORT u32 GetObjectType(handle);

#define LIVE 70000
static handle app, live[LIVE];
static u32 order, painted;
static u64 value(handle h) { return (u64)h; }

static u64 __stdcall proc(handle w, u32 id, u64 wp, u64 lp) {
    if (id == 15) {
        paint_info info;
        handle dc = BeginPaint(w, &info);
        if (dc && dc == info.dc && EndPaint(w, &info)) ++painted;
        return 0;
    }
    return DefWindowProcW(w, id, wp, lp);
}

// Each hook appends its digit, so 21 means the newer one ran first.
static u64 first_hook(int code, u64 wp, u64 lp) { order = order * 10 + 1; return CallNextHookEx(0, code, wp, lp); }
static u64 second_hook(int code, u64 wp, u64 lp) { order = order * 10 + 2; return CallNextHookEx(0, code, wp, lp); }

static int run(void) {
    app = GetModuleHandleW(0);
    const window_class c = { .proc = proc, .instance = app, .class_name = W("TransmuteHandles") };
    handle top;
    if (!RegisterClassW(&c) ||
        !(top = CreateWindowExW(0, c.class_name, W("handles"), 0x10000000, 0, 0, 200, 100, 0, 0, app, 0))) return 1;
    UpdateWindow(top);
    const u32 gdi = GetGuiResources(GetCurrentProcess(), 0), user = GetGuiResources(GetCurrentProcess(), 1);
    if (!gdi && !user) return 2;

    // 160,000 handles through the same few slots.
    handle stale = CreateSolidBrush(1), stale_menu = CreatePopupMenu();
    if (!DeleteObject(stale) || !DestroyMenu(stale_menu)) return 3;
    for (u32 i = 0; i < 40000; ++i) {
        handle brush = CreateSolidBrush(i), pen = CreatePen(0, 1, i), region = CreateRectRgn(0, 0, 1, 1), menu = CreatePopupMenu();
        if (!brush || !pen || !region || !menu) return 4;
        if (brush == stale || pen == stale || region == stale || menu == stale ||
            brush == stale_menu || pen == stale_menu || region == stale_menu || menu == stale_menu) return 5;
        // Live handles differ in their low words too.
        if (!(value(brush) & 0xffff) || !((value(brush) ^ value(pen)) & 0xffff) || value(menu) >> 31) return 6;
        if (GetObjectType(brush) != 2 || GetObjectType(pen) != 1 || GetObjectType(region) != 8) return 7;
        if (!DeleteObject(brush) || !DeleteObject(pen) || !DeleteObject(region) || !DestroyMenu(menu)) return 8;
        if (i % 1000 == 0 && (GetObjectType(stale) || DeleteObject(stale) || IsMenu(stale_menu))) return 9;
    }
    // Windows, their DCs and paint DCs.
    handle gone = 0;
    for (u32 i = 0; i < 2000; ++i) {
        handle w = CreateWindowExW(0, c.class_name, W("child"), 0x50000000, 0, 0, 10, 10, top, 0, app, 0);
        handle dc = GetDC(w), memory = CreateCompatibleDC(dc);
        if (!w || !dc || !memory || w == gone) return 10;
        if (!DeleteDC(memory) || !ReleaseDC(w, dc) || !DestroyWindow(w) || IsWindow(w)) return 11;
        if (!gone) gone = w;
        if (IsWindow(gone)) return 12;
    }
    painted = 0;
    for (u32 i = 0; i < 20000; ++i)
        if (!InvalidateRect(top, 0, 1) || !UpdateWindow(top)) return 13;
    if (painted != 20000) return 14;
    if (GetGuiResources(GetCurrentProcess(), 0) != gdi || GetGuiResources(GetCurrentProcess(), 1) != user) return 15;

    // Order follows creation even when a newer handle has a lower value.
    handle older_child = CreateWindowExW(0, W("Button"), W("a"), 0x50010000, 0, 0, 10, 10, top, (handle)1, app, 0);
    handle older = SetWindowsHookExW(4, first_hook, 0, GetCurrentThreadId());
    if (!older || !older_child) return 16;
    u32 held = 0;
    do {
        if (held == LIVE || !(live[held] = CreateSolidBrush(held))) return 17;
    } while (value(live[held++]) > value(older) && held < 20000);
    handle newer = SetWindowsHookExW(4, second_hook, 0, GetCurrentThreadId());
    handle newer_child = CreateWindowExW(0, W("Button"), W("b"), 0x50010000, 0, 0, 10, 10, top, (handle)2, app, 0);
    order = 0;
    SendMessageW(top, 0x400, 0, 0);
    if (!newer || !newer_child || order != 21) return 18;
    if (GetNextDlgTabItem(top, older_child, 0) != newer_child || GetNextDlgTabItem(top, newer_child, 0) != older_child) return 19;
    if (!UnhookWindowsHookEx(older)) return 20;
    order = 0;
    SendMessageW(top, 0x400, 0, 0);
    if (order != 2 || !UnhookWindowsHookEx(newer) || UnhookWindowsHookEx(older)) return 21;
    if (!DestroyWindow(older_child) || !DestroyWindow(newer_child)) return 22;

    // Every handle in use: creation fails and the program goes on.
    while (held < LIVE && (live[held] = CreateSolidBrush(held))) ++held;
    if (held == LIVE || held < 9000) return 23;
    SetLastError(0);
    if (CreateWindowExW(0, c.class_name, W("none"), 0, 0, 0, 10, 10, 0, 0, app, 0) || !GetLastError()) return 24;
    while (held) if (!DeleteObject(live[--held])) return 25;
    handle again = CreateWindowExW(0, c.class_name, W("again"), 0, 0, 0, 10, 10, 0, 0, app, 0);
    if (!again || !DestroyWindow(again)) return 26;
    if (GetGuiResources(GetCurrentProcess(), 0) != gdi || GetGuiResources(GetCurrentProcess(), 1) != user) return 27;
    return DestroyWindow(top) ? 0 : 28;
}

int entry(void) {
    const int code = run();
    if (code) return code;
    return PRINT("GUI handles OK\n") ? 0 : 99;
}
