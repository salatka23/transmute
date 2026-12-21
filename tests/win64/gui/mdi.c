// An MDI frame, client and children driven through the MDI messages,
// DefFrameProc and DefMDIChildProc, plus window and DC scrolling.
#include "api.h"

typedef u64 (*wndproc)(handle, u32, u64, u64);
typedef struct {
    u32 style; wndproc proc; int class_extra, window_extra;
    handle instance, icon, cursor, background; const u16 *menu, *name;
} window_class;
typedef struct { int left, top, right, bottom; } rect;
typedef struct { handle window; u32 id; u64 w, l; u32 time; int x, y; u32 reserved; } message;
typedef struct { const u16 *klass, *title; handle owner; int x, y, cx, cy; u32 style; u64 param; } mdi_create;
typedef struct { handle window_menu; u32 first_child; } client_create;
typedef struct { u32 size; int width, height; u16 planes, depth; u32 compression, image_size; int xres, yres; u32 used, important; } bitmap_header;

IMPORT u16 RegisterClassW(const window_class*);
IMPORT handle CreateWindowExW(u32, const u16*, const u16*, u32, int, int, int, int, handle, handle, handle, handle);
IMPORT u64 DefWindowProcW(handle, u32, u64, u64);
IMPORT u64 DefFrameProcW(handle, handle, u32, u64, u64);
IMPORT u64 DefMDIChildProcW(handle, u32, u64, u64);
IMPORT int TranslateMDISysAccel(handle, message*);
IMPORT handle CreateMDIWindowW(const u16*, const u16*, u32, int, int, int, int, handle, handle, u64);
IMPORT u64 SendMessageW(handle, u32, u64, u64);
IMPORT int DestroyWindow(handle);
IMPORT int IsWindow(handle);
IMPORT int GetClientRect(handle, rect*);
IMPORT int GetWindowRect(handle, rect*);
IMPORT int SetWindowPos(handle, handle, int, int, int, int, u32);
IMPORT int GetDlgCtrlID(handle);
IMPORT handle GetDC(handle);
IMPORT int ReleaseDC(handle, handle);
IMPORT int FillRect(handle, const rect*, handle);
IMPORT int ScrollWindow(handle, int, int, const rect*, const rect*);
IMPORT int ScrollWindowEx(handle, int, int, const rect*, const rect*, handle, rect*, u32);
IMPORT int ScrollDC(handle, int, int, const rect*, const rect*, handle, rect*);
IMPORT int EnableScrollBar(handle, u32, u32);
IMPORT handle CreateSolidBrush(u32);
IMPORT int DeleteObject(handle);
IMPORT u32 GetPixel(handle, int, int);
IMPORT handle CreateRectRgn(int, int, int, int);
IMPORT handle CreateCompatibleDC(handle);
IMPORT int DeleteDC(handle);
IMPORT handle CreateDIBSection(handle, const bitmap_header*, u32, void**, handle, u32);
IMPORT handle SelectObject(handle, handle);
IMPORT handle GetStockObject(int);

static handle client;
static int activations;
static u64 __stdcall frame_proc(handle w, u32 m, u64 wp, u64 lp) {
    return DefFrameProcW(w, client, m, wp, lp);
}
static u64 __stdcall child_proc(handle w, u32 m, u64 wp, u64 lp) {
    if (m == 0x222 && (handle)lp == w) ++activations; // WM_MDIACTIVATE: this child activated
    return DefMDIChildProcW(w, m, wp, lp);
}
static u64 __stdcall plain_proc(handle w, u32 m, u64 wp, u64 lp) { return DefWindowProcW(w, m, wp, lp); }

static const u16 frame_class[] = {'F', 'r', 'a', 'm', 'e', 0};
static const u16 child_class[] = {'D', 'o', 'c', 0};
static const u16 plain_class[] = {'P', 'l', 'a', 'i', 'n', 0};
static const u16 mdi_class[] = {'M', 'D', 'I', 'C', 'L', 'I', 'E', 'N', 'T', 0};
static const u16 button_class[] = {'B', 'u', 't', 't', 'o', 'n', 0};

int entry(void) {
    window_class frame_cls = {0, frame_proc, 0, 0, 0, 0, 0, 0, 0, frame_class};
    window_class child_cls = {0, child_proc, 0, 0, 0, 0, 0, 0, 0, child_class};
    window_class plain_cls = {0, plain_proc, 0, 0, 0, 0, 0, 0, 0, plain_class};
    if (!RegisterClassW(&frame_cls) || !RegisterClassW(&child_cls) || !RegisterClassW(&plain_cls)) return 1;
    handle frame = CreateWindowExW(0, frame_class, frame_class, 0x10cf0000, 0, 0, 640, 480, 0, 0, 0, 0);
    client_create ccs = {0, 100};
    client = CreateWindowExW(0, mdi_class, 0, 0x52000000, 0, 0, 0, 0, frame, (handle)0xcac, 0, &ccs);
    if (!frame || !client) return 2;
    rect frame_area, client_area;
    SetWindowPos(frame, 0, 0, 0, 600, 400, 0x16); // the frame's WM_SIZE resizes the client
    GetClientRect(frame, &frame_area);
    GetClientRect(client, &client_area);
    if (client_area.right != frame_area.right || client_area.bottom != frame_area.bottom) return 3;

    mdi_create mc = {child_class, child_class, 0, (int)0x80000000, (int)0x80000000, (int)0x80000000, (int)0x80000000, 0, 7};
    handle one = (handle)SendMessageW(client, 0x220, 0, (u64)&mc);
    handle two = (handle)SendMessageW(client, 0x220, 0, (u64)&mc);
    if (!one || !two) return 4;
    if (GetDlgCtrlID(one) != 100) return 24;
    if (GetDlgCtrlID(two) != 101) return 25;
    u32 maximized = 9;
    if ((handle)SendMessageW(client, 0x229, 0, (u64)&maximized) != two || maximized || activations != 2) return 5;
    SendMessageW(client, 0x224, 0, 0); // WM_MDINEXT
    if ((handle)SendMessageW(client, 0x229, 0, 0) != one) return 6;
    SendMessageW(client, 0x225, (u64)one, 0); // WM_MDIMAXIMIZE
    rect child_area;
    GetClientRect(one, &child_area);
    if ((handle)SendMessageW(client, 0x229, 0, (u64)&maximized) != one || !maximized ||
        child_area.right != client_area.right) return 7;
    SendMessageW(client, 0x223, (u64)one, 0); // WM_MDIRESTORE
    SendMessageW(client, 0x229, 0, (u64)&maximized);
    if (maximized) return 8;
    static const u16 third_title[] = {'T', 'h', 'r', 'e', 'e', 0};
    handle three = CreateMDIWindowW(child_class, third_title, 0, (int)0x80000000, (int)0x80000000, 200, 150, client, 0, 0);
    if (!three || (handle)SendMessageW(client, 0x229, 0, 0) != three) return 9;
    SendMessageW(frame, 0x111, 101, 0); // the window-menu command of child two
    if ((handle)SendMessageW(client, 0x229, 0, 0) != two) return 10;
    SendMessageW(client, 0x221, (u64)two, 0); // WM_MDIDESTROY
    handle now = (handle)SendMessageW(client, 0x229, 0, 0);
    if (IsWindow(two) || !now || now == two) return 11;
    SendMessageW(three, 0x10, 0, 0); // WM_CLOSE through DefMDIChildProc
    if (IsWindow(three) || (handle)SendMessageW(client, 0x229, 0, 0) != one) return 12;
    if (!SendMessageW(client, 0x227, 0, 0)) return 13; // WM_MDICASCADE
    message msg = {client, 0x200, 0, 0};
    if (TranslateMDISysAccel(client, &msg)) return 14;

    // ScrollWindowEx moves pixels; the uncovered strip needs paint.
    handle plain = CreateWindowExW(0, plain_class, plain_class, 0x10cf0000, 0, 0, 100, 60, 0, 0, 0, 0);
    handle button = CreateWindowExW(0, button_class, button_class, 0x50000000, 10, 10, 30, 20, plain, (handle)5, 0, 0);
    if (!plain || !button) return 15;
    handle dc = GetDC(plain), red = CreateSolidBrush(0x0000ff);
    rect strip = {0, 0, 20, 60};
    FillRect(dc, &strip, red);
    handle update = CreateRectRgn(0, 0, 0, 0);
    rect updated;
    if (ScrollWindowEx(plain, 10, 0, 0, 0, update, &updated, 2) != 2) return 16;
    if (updated.left != 0 || updated.right != 10 || GetPixel(dc, 25, 5) != 0x0000ff) return 17;
    rect before, after;
    GetWindowRect(button, &before);
    if (!ScrollWindow(plain, 0, 5, 0, 0)) return 18;
    GetWindowRect(button, &after);
    if (after.top != before.top + 5) return 19;
    ReleaseDC(plain, dc);
    if (!EnableScrollBar(plain, 1, 3) || EnableScrollBar(plain, 1, 3)) return 20;

    // ScrollDC on a memory DC.
    bitmap_header header = {sizeof(header), 16, -16, 1, 32, 0, 0, 0, 0, 0, 0};
    void *bits;
    handle memory = CreateCompatibleDC(0), section = CreateDIBSection(0, &header, 0, &bits, 0, 0);
    SelectObject(memory, section);
    rect all = {0, 0, 16, 16}, corner = {0, 0, 4, 4};
    FillRect(memory, &all, GetStockObject(0));
    FillRect(memory, &corner, red);
    if (!ScrollDC(memory, 4, 4, 0, 0, 0, &updated) || GetPixel(memory, 5, 5) != 0x0000ff || updated.right != 16) return 21;
    DeleteDC(memory);
    DeleteObject(section);
    DeleteObject(red);
    DeleteObject(update);
    if (!DestroyWindow(plain) || !DestroyWindow(frame)) return 22;
    return PRINT("GUI MDI and scrolling OK\n") ? 0 : 23;
}
