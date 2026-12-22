// The non-client area: borders, caption, menu bar and scroll bars lie between
// the window rectangle and the client rectangle, AdjustWindowRectEx predicts
// their size, and WM_NCCALCSIZE lets a program change it.
#include "api.h"

typedef u64 (*wndproc)(handle,u32,u64,u64);
typedef struct {
    u32 style; wndproc proc; int class_extra, window_extra;
    handle instance, icon, cursor, background; const void *menu_name, *class_name;
} window_class;
typedef struct { int left, top, right, bottom; } rect;
typedef struct { int x, y; } point;
typedef struct { handle window, after; int x, y, width, height; u32 flags; } window_pos;
typedef struct { rect rects[3]; window_pos* pos; } nc_params;
typedef struct { point reserved, size, position, least, most; } min_max;
typedef struct { u32 length, flags, show; point min, max; rect normal; } placement;
typedef struct { u32 size, mask; int low, high; u32 page; int position, track; } scroll_info;

IMPORT u16 RegisterClassW(const window_class*);
IMPORT handle CreateWindowExW(u32,const u16*,const u16*,u32,int,int,int,int,handle,handle,handle,handle);
IMPORT int DestroyWindow(handle);
IMPORT handle GetTopWindow(handle);
IMPORT u64 DefWindowProcW(handle,u32,u64,u64);
IMPORT u64 SendMessageW(handle,u32,u64,u64);
IMPORT int AdjustWindowRectEx(rect*,u32,int,u32);
IMPORT int GetWindowRect(handle,rect*);
IMPORT int GetClientRect(handle,rect*);
IMPORT int ClientToScreen(handle,point*);
IMPORT int SetWindowPos(handle,handle,int,int,int,int,u32);
IMPORT int MoveWindow(handle,int,int,int,int,int);
IMPORT int ShowWindow(handle,int);
IMPORT int IsZoomed(handle);
IMPORT int IsIconic(handle);
IMPORT int GetWindowPlacement(handle,placement*);
IMPORT u64 GetWindowLongPtrW(handle,int);
IMPORT u64 SetWindowLongPtrW(handle,int,u64);
IMPORT handle CreateMenu(void);
IMPORT int AppendMenuW(handle,u32,u64,const u16*);
IMPORT int SetMenu(handle,handle);
IMPORT int ShowScrollBar(handle,int,int);
IMPORT int SetScrollInfo(handle,int,const scroll_info*,int);
IMPORT int GetSystemMetrics(int);
IMPORT handle GetWindowDC(handle);
IMPORT int ReleaseDC(handle,handle);

enum {
    WM_MOVE = 3, WM_SIZE = 5, WM_CLOSE = 16, WM_GETMINMAXINFO = 0x24, WM_WINDOWPOSCHANGED = 0x47,
    WM_NCCREATE = 0x81, WM_NCCALCSIZE = 0x83, WM_NCHITTEST = 0x84, WM_CREATE = 1, WM_SYSCOMMAND = 0x112
};
#define OVERLAPPEDWINDOW 0x00cf0000u

static handle app;
static u32 log[64], count;       // the messages seen since reset()
static u64 last_size, last_move; // lParam
static u32 size_kind, changed_flags, calc_all;
static int custom, closing, least_width;
static handle parent;            // of the child whose creation is watched
static int early, listed;        // GetTopWindow found it in WM_NCCREATE and in WM_CREATE

static void reset(void) { count = 0; last_size = last_move = ~0ull; size_kind = 99; changed_flags = 0; calc_all = 0; }
static int seen(u32 id) {
    int n = 0;
    for (u32 i = 0; i < count; ++i) n += log[i] == id;
    return n;
}
static u32 at(u32 id) {
    for (u32 i = 0; i < count; ++i) if (log[i] == id) return i;
    return 1000;
}

static u64 __stdcall proc(handle w, u32 id, u64 wp, u64 lp) {
    if (count < 64) log[count++] = id;
    if (id == WM_SIZE) { last_size = lp; size_kind = (u32)wp; }
    if (id == WM_MOVE) last_move = lp;
    if (id == WM_WINDOWPOSCHANGED) changed_flags = ((window_pos*)lp)->flags;
    if (parent && id == WM_NCCREATE) early += GetTopWindow(parent) == w;
    if (parent && id == WM_CREATE) listed += GetTopWindow(parent) == w;
    if (id == WM_CLOSE) { ++closing; return 0; }
    if (id == WM_GETMINMAXINFO && least_width) { ((min_max*)lp)->least.x = least_width; return 0; }
    if (id == WM_NCCALCSIZE) {
        calc_all += (u32)wp;
        if (custom) { // a program that draws its own frame, 5 pixels on each side
            rect* r = (rect*)lp;
            r->left += 5; r->top += 5; r->right -= 5; r->bottom -= 5;
            return 0;
        }
    }
    return DefWindowProcW(w, id, wp, lp);
}

static int is(rect r, int left, int top, int right, int bottom) {
    return r.left == left && r.top == top && r.right == right && r.bottom == bottom;
}
static u64 pack(int x, int y) { return ((u32)x & 0xffff) | ((u32)y << 16); }

// The client area on the screen.
static rect client(handle w) {
    rect r = {0}; point p = {0, 0};
    GetClientRect(w, &r);
    ClientToScreen(w, &p);
    r.left = p.x; r.top = p.y; r.right += p.x; r.bottom += p.y;
    return r;
}

// AdjustWindowRectEx on the client area gives the window rectangle.
static int agrees(handle w, int menu) {
    rect want = client(w), have;
    GetWindowRect(w, &have);
    AdjustWindowRectEx(&want, (u32)GetWindowLongPtrW(w, -16), menu, (u32)GetWindowLongPtrW(w, -20));
    return is(want, have.left, have.top, have.right, have.bottom);
}

static int run(void) {
    rect r, c, whole;
    app = GetModuleHandleW(0);
    window_class k = {0};
    k.proc = proc; k.instance = app; k.class_name = W("nonclient");
    if (!RegisterClassW(&k)) return 1;

    static const struct { u32 style, extended; } kinds[] = {
        {OVERLAPPEDWINDOW, 0}, {0x80000000, 0}, {0x80800000, 0}, {0x80c00000, 0}, {0x80c80000, 1},
        {0x80040000, 0}, {OVERLAPPEDWINDOW, 0x200}, {0x80000000, 0x200}, {0x00ca0000, 0}, {0x80880000, 0x80},
    };
    handle w;
    for (u32 i = 0; i < sizeof(kinds) / sizeof(*kinds); ++i) {
        w = CreateWindowExW(kinds[i].extended, k.class_name, 0, kinds[i].style, 40, 50, 400, 300, 0, 0, app, 0);
        if (!w) return 100 + (int)i;
        GetWindowRect(w, &r);
        if (!is(r, 40, 50, 440, 350)) return 120 + (int)i;
        if (!agrees(w, 0)) return 140 + (int)i;
        DestroyWindow(w);
    }

    // Order of the messages during creation. WM_SIZE and WM_MOVE are about the client area.
    reset();
    w = CreateWindowExW(0, k.class_name, 0, OVERLAPPEDWINDOW, 40, 50, 400, 300, 0, 0, app, 0);
    if (!w || at(WM_GETMINMAXINFO) != 0 || at(WM_NCCREATE) != 1 || at(WM_NCCALCSIZE) != 2 || at(WM_CREATE) != 3 || calc_all)
        return 10;
    c = client(w);
    if (last_size != pack(c.right - c.left, c.bottom - c.top) || last_move != pack(c.left, c.top)) return 11;
    if (c.top - 50 != GetSystemMetrics(4) + (c.left - 40)) return 12; // the caption is above the border width

    // A child joins its siblings after WM_NCCREATE: a parent that lays out its
    // children while that message runs does not size an unfinished one.
    parent = w;
    if (!CreateWindowExW(0, k.class_name, 0, 0x50000000, 0, 0, 0, 0, w, 0, app, 0) || early || listed != 1) return 13;
    parent = 0;

    // A program sizes its window from the wanted client area and gets that area.
    rect want = {0, 0, 320, 200};
    AdjustWindowRectEx(&want, OVERLAPPEDWINDOW, 0, 0);
    reset();
    if (!SetWindowPos(w, 0, 0, 0, want.right - want.left, want.bottom - want.top, 0x16)) return 13; // NOMOVE NOZORDER NOACTIVATE
    GetClientRect(w, &r);
    if (!is(r, 0, 0, 320, 200) || last_size != pack(320, 200) || seen(WM_SIZE) != 1 || seen(WM_MOVE)) return 14;
    if (calc_all != 1 || !(changed_flags & 0x1000) || (changed_flags & 0x800)) return 15;
    // The same size again: no WM_SIZE, so a program that adjusts its window in WM_SIZE comes to rest.
    reset();
    SetWindowPos(w, 0, 0, 0, want.right - want.left, want.bottom - want.top, 0x16);
    if (seen(WM_SIZE) || seen(WM_NCCALCSIZE) || (changed_flags & 0x1803) != (changed_flags ? 0x1803u : 0)) return 16;
    // Only a move.
    reset();
    c = client(w);
    SetWindowPos(w, 0, 60, 80, 0, 0, 0x15);
    if (seen(WM_SIZE) || seen(WM_MOVE) != 1 || last_move != pack(c.left + 20, c.top + 30)) return 17;

    // A menu bar takes height from the client area.
    handle menu = CreateMenu();
    AppendMenuW(menu, 0, 7, W("File"));
    GetWindowRect(w, &whole);
    reset();
    if (!SetMenu(w, menu) || !agrees(w, 1)) return 20;
    GetWindowRect(w, &r);
    if (!is(r, whole.left, whole.top, whole.right, whole.bottom)) return 21;
    GetClientRect(w, &r);
    if (r.bottom != 200 - GetSystemMetrics(15) || last_size != pack(320, r.bottom)) return 22;
    if (!SetMenu(w, 0) || !agrees(w, 0)) return 23;

    // Scroll bars: by style, by a range worth scrolling, and by request.
    const int bar = GetSystemMetrics(2);
    if (!ShowScrollBar(w, 1, 1) || !(GetWindowLongPtrW(w, -16) & 0x200000)) return 30;
    GetClientRect(w, &r);
    if (r.right != 320 - bar || r.bottom != 200) return 31;
    scroll_info s = {sizeof(s), 3, 0, 10, 100, 0, 0};
    SetScrollInfo(w, 1, &s, 1); // the page holds everything
    GetClientRect(w, &r);
    if (r.right != 320 || (GetWindowLongPtrW(w, -16) & 0x200000)) return 32;
    s.high = 500;
    SetScrollInfo(w, 0, &s, 1);
    GetClientRect(w, &r);
    if (r.right != 320 || r.bottom != 200 - bar || !(GetWindowLongPtrW(w, -16) & 0x100000)) return 33;
    s.high = 10; s.mask = 3 | 8; // SIF_DISABLENOSCROLL
    SetScrollInfo(w, 0, &s, 1);
    if (!(GetWindowLongPtrW(w, -16) & 0x100000)) return 34;
    ShowScrollBar(w, 3, 0);
    GetClientRect(w, &r);
    if (!is(r, 0, 0, 320, 200)) return 35;

    // Hit testing with screen coordinates.
    GetWindowRect(w, &whole);
    c = client(w);
    const int middle = (whole.left + whole.right) / 2;
    if (SendMessageW(w, WM_NCHITTEST, 0, pack(c.left, c.top)) != 1) return 40;                      // HTCLIENT
    if (SendMessageW(w, WM_NCHITTEST, 0, pack(middle, c.top - 1)) != 2) return 41;                  // HTCAPTION
    if (SendMessageW(w, WM_NCHITTEST, 0, pack(whole.left, whole.bottom - 1)) != 16) return 42;      // HTBOTTOMLEFT
    if (SendMessageW(w, WM_NCHITTEST, 0, pack(whole.right - 1, (c.top + c.bottom) / 2)) != 11) return 43; // HTRIGHT
    if (SendMessageW(w, WM_NCHITTEST, 0, pack(whole.right, c.top))) return 44;                      // HTNOWHERE

    // Maximize, minimize and restore change the rectangles and report how.
    placement p = {sizeof(p)};
    reset();
    ShowWindow(w, 3);
    if (!IsZoomed(w) || size_kind != 2 || !agrees(w, 0)) return 50;
    c = client(w);
    if (c.left != 0 || c.right != GetSystemMetrics(0) || last_size != pack(c.right, c.bottom - c.top)) return 51;
    if (!GetWindowPlacement(w, &p) || p.show != 3 ||
        !is(p.normal, whole.left, whole.top, whole.right, whole.bottom)) return 52;
    reset();
    ShowWindow(w, 6);
    if (!IsIconic(w) || IsZoomed(w) || size_kind != 1 || last_size) return 53;
    GetClientRect(w, &r);
    if (!is(r, 0, 0, 0, 0)) return 54;
    if (!GetWindowPlacement(w, &p) || p.show != 2 || !(p.flags & 2)) return 55; // WPF_RESTORETOMAXIMIZED
    ShowWindow(w, 9);
    if (!IsZoomed(w) || IsIconic(w)) return 56;
    reset();
    SendMessageW(w, WM_SYSCOMMAND, 0xf120, 0); // SC_RESTORE
    GetWindowRect(w, &r);
    if (IsZoomed(w) || size_kind || !is(r, whole.left, whole.top, whole.right, whole.bottom)) return 57;
    SendMessageW(w, WM_SYSCOMMAND, 0xf060, 0); // SC_CLOSE
    if (closing != 1) return 58;

    // The smallest size the program allows.
    least_width = 250;
    MoveWindow(w, 10, 10, 100, 200, 0);
    GetWindowRect(w, &r);
    if (!is(r, 10, 10, 260, 210)) return 60;
    least_width = 0;

    // A program that computes the client area itself, at creation and on SWP_FRAMECHANGED.
    custom = 1;
    reset();
    if (!SetWindowPos(w, 0, 0, 0, 0, 0, 0x37) || calc_all != 1 || !seen(WM_SIZE)) return 70;
    c = client(w);
    if (!is(c, 15, 15, 255, 205)) return 71;
    DestroyWindow(w);
    w = CreateWindowExW(0, k.class_name, 0, 0x80000000, 20, 30, 100, 80, 0, 0, app, 0);
    if (!w || !is(client(w), 25, 35, 115, 105)) return 72;
    custom = 0;
    handle dc = GetWindowDC(w);
    if (!dc || !ReleaseDC(w, dc)) return 73;

    // A child is placed in the client area of its parent; its own border is inside its rectangle.
    handle child = CreateWindowExW(0x200, k.class_name, 0, 0x50000000, 7, 9, 50, 40, w, 0, app, 0);
    if (!child || !GetWindowRect(child, &r) || !is(r, 32, 44, 82, 84) || !is(client(child), 34, 46, 80, 82)) return 80;

    // Style rules: a window that is no child or popup has a caption, and top-level windows clip siblings.
    DestroyWindow(w);
    w = CreateWindowExW(0, k.class_name, 0, 0, 0, 0, 200, 200, 0, 0, app, 0);
    if ((GetWindowLongPtrW(w, -16) & 0x84c00000) != 0x04c00000 || !(GetWindowLongPtrW(w, -20) & 0x100)) return 90;
    return DestroyWindow(w) ? 0 : 91;
}

int entry(void) {
    const int code = run();
    if (code) return code;
    return PRINT("non-client area OK\n") ? 0 : 99;
}
