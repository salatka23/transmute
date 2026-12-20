// An owned, freestanding PE32+ program. The structures here are Win64 wire
// layouts, independent of the runtime's implementation and the host SDK.
#include "api.h"

typedef u64 (*wndproc)(handle, u32, u64, u64);
typedef struct {
    u32 size, style;
    wndproc proc;
    int class_extra, window_extra;
    handle instance, icon, cursor, background;
    const u16 *menu_name, *class_name;
    handle small_icon;
} window_class;
typedef struct {
    handle param, instance, menu, parent;
    int height, width, y, x;
    u32 style;
    const u16 *title, *class_name;
    u32 ex_style;
} create_info;
typedef struct { int left, top, right, bottom; } rect;
typedef struct { int width, height; } size;
typedef struct {
    handle dc;
    int erase;
    rect dirty;
    int restore, update;
    u8 reserved[32];
} paint;
typedef struct {
    handle window;
    u32 message;
    u64 w, l;
    u32 time;
    int x, y;
    u32 reserved;
} message;

_Static_assert(sizeof(window_class) == 80 && sizeof(create_info) == 80, "Win64 window layout");
_Static_assert(sizeof(paint) == 72 && sizeof(message) == 48, "Win64 message layout");

IMPORT u16 RegisterClassExW(const window_class*);
IMPORT int UnregisterClassW(const u16*, handle);
IMPORT handle CreateWindowExW(u32, const u16*, const u16*, u32, int, int, int, int,
                              handle, handle, handle, handle);
IMPORT int IsWindow(handle);
IMPORT int IsWindowVisible(handle);
IMPORT int ShowWindow(handle, int);
IMPORT int GetClientRect(handle, rect*);
IMPORT int UpdateWindow(handle);
IMPORT int InvalidateRect(handle, const rect*, int);
IMPORT u64 DefWindowProcW(handle, u32, u64, u64);
IMPORT u64 GetWindowLongPtrW(handle, int);
IMPORT u64 SetWindowLongPtrW(handle, int, u64);
IMPORT u64 SendMessageW(handle, u32, u64, u64);
IMPORT int PostMessageW(handle, u32, u64, u64);
IMPORT int GetMessageW(message*, handle, u32, u32);
IMPORT int PeekMessageW(message*, handle, u32, u32, u32);
IMPORT int TranslateMessage(const message*);
IMPORT u64 DispatchMessageW(const message*);
IMPORT void PostQuitMessage(int);
IMPORT handle BeginPaint(handle, paint*);
IMPORT int EndPaint(handle, const paint*);
IMPORT handle GetDC(handle);
IMPORT int ReleaseDC(handle, handle);
IMPORT int FillRect(handle, const rect*, handle);
IMPORT handle CreateSolidBrush(u32);
IMPORT int DeleteObject(handle);
IMPORT u32 SetPixel(handle, int, int, u32);
IMPORT u32 GetPixel(handle, int, int);
IMPORT u32 SetTextColor(handle, u32);
IMPORT int SetBkMode(handle, int);
IMPORT int GetTextExtentPoint32W(handle, const u16*, int, size*);
IMPORT int TextOutW(handle, int, int, const u16*, int);

enum { CREATE = 1, DESTROY = 2, PAINT = 15, CLOSE = 16, QUIT = 18, NCCREATE = 129,
       NCDESTROY = 130, CHECK = 0x8007, FINISH = 0x8008, USERDATA = -21 };
static window_class cls;
static u32 stage, failure;
static const rect patch = { 5, 6, 12, 9 };

static u32 render(handle window) {
    paint ps;
    rect area;
    size extent;
    handle dc = BeginPaint(window, &ps);
    if (!dc || ps.dc != dc || !GetClientRect(window, &area)) return 31;
    if (area.left != 0 || area.top != 0 || area.right != 80 || area.bottom != 40) return 32;
    if (stage == 3) {
        if (ps.dirty.left || ps.dirty.top || ps.dirty.right != 80 || ps.dirty.bottom != 40) return 33;
        handle base = CreateSolidBrush(0x003366cc), mark = CreateSolidBrush(0x00775511);
        if (!base || !mark || !FillRect(dc, &area, base) || !FillRect(dc, &patch, mark)) return 34;
        if (!DeleteObject(base) || !DeleteObject(mark) || DeleteObject(mark)) return 35;
        if (GetPixel(dc, 5, 6) != 0x00775511 || GetPixel(dc, 11, 8) != 0x00775511 ||
            GetPixel(dc, 12, 8) != 0x003366cc || GetPixel(dc, 5, 9) != 0x003366cc ||
            GetPixel(dc, 80, 2) != (u32)-1 || GetPixel(dc, -1, 2) != (u32)-1) return 36;
        if (SetPixel(dc, 1, 2, 0x00bada55) != 0x00bada55) return 37;
        if (!SetBkMode(dc, 1) || SetTextColor(dc, 0x00ffffff) == (u32)-1 ||
            !GetTextExtentPoint32W(dc, W("FX"), 2, &extent) || extent.width <= 0 ||
            extent.height <= 0 || !TextOutW(dc, 15, 15, W("FX"), 2)) return 38;
        // Exact glyph metrics depend on the host. Require visible ink in
        // the measured bounds without matching a particular system font.
        int ink = 0;
        for (int y = 15; !ink && y < 15 + extent.height && y < 40; ++y)
            for (int x = 15; !ink && x < 15 + extent.width && x < 80; ++x)
                ink = GetPixel(dc, x, y) != 0x003366cc;
        if (!ink) return 39;
    } else if (stage == 4) {
        if (ps.dirty.left != 5 || ps.dirty.top != 6 || ps.dirty.right != 12 || ps.dirty.bottom != 9)
            return 40;
        if (GetPixel(dc, 5, 6) != 0x00775511 || GetPixel(dc, 1, 2) != (u32)-1) return 41;
        // Writes during BeginPaint must respect the update region.
        if (SetPixel(dc, 1, 2, 0) != (u32)-1 || SetPixel(dc, 5, 6, 0x0000ff00) != 0x0000ff00)
            return 42;
    } else return 43;
    if (!EndPaint(window, &ps)) return 44;
    ++stage;
    return 0;
}

static u64 window_proc(handle window, u32 msg, u64 w, u64 l) {
    if (msg == NCCREATE) {
        const create_info* info = (const create_info*)l;
        if (stage || !info || info->param != &stage || info->instance != cls.instance ||
            info->width != 80 || info->height != 40 || info->x != 10 || info->y != 20 ||
            info->title[0] != 'F' || info->title[1] != 0x03a9) failure = 21;
        if (SetWindowLongPtrW(window, USERDATA, (u64)&stage)) failure = 22;
        stage = 1;
    } else if (msg == CREATE) {
        if (stage != 1 || GetWindowLongPtrW(window, USERDATA) != (u64)&stage) failure = 23;
        stage = 2;
        if (SendMessageW(window, CHECK, 0xabcdef0123456789ull, 37) != 0xabcdef01234567aeull)
            failure = 24;
        return 0;
    } else if (msg == CHECK) {
        if (stage != 2) failure = 25;
        stage = 3;
        return w + l;
    } else if (msg == PAINT) {
        u32 error = render(window);
        if (error) failure = error;
        return 0;
    } else if (msg == FINISH) {
        if (stage != 5 || w != 0x1020304050607080ull || l != 9) failure = 26;
        stage = 6;
        if (!PostMessageW(window, CLOSE, 0, 0)) failure = 27;
        return 0;
    } else if (msg == DESTROY) {
        if (stage != 6 || !IsWindow(window)) failure = 28;
        stage = 7;
        PostQuitMessage(71);
        return 0;
    } else if (msg == NCDESTROY) {
        if (stage != 7) failure = 29;
        stage = 8;
    }
    return DefWindowProcW(window, msg, w, l);
}

int entry(void) {
    cls.size = sizeof(cls);
    cls.proc = window_proc;
    cls.instance = GetModuleHandleW(0);
    cls.class_name = W("TransmuteOffscreen");
    u16 atom = RegisterClassExW(&cls);
    if (!atom || RegisterClassExW(&cls) || GetLastError() != 1410) return 1;
    handle window = CreateWindowExW(0, (const u16*)(u64)atom, W("F\u03a9"), 0x80000000,
                                    10, 20, 80, 40, 0, 0, cls.instance, &stage);
    if (failure) return failure;
    if (!window || !IsWindow(window) || IsWindowVisible(window) || stage != 3) return 2;
    if (UnregisterClassW(cls.class_name, cls.instance) || GetLastError() != 1412) return 3;
    if (ShowWindow(window, 5) || !IsWindowVisible(window) || !UpdateWindow(window)) return 4;
    if (failure) return failure;
    if (stage != 4 || !InvalidateRect(window, &patch, 0) || !UpdateWindow(window)) return 5;
    if (failure) return failure;
    if (stage != 5 || !UpdateWindow(window) || stage != 5) return 6;
    handle dc = GetDC(window);
    if (!dc || GetPixel(dc, 5, 6) != 0x0000ff00 || GetPixel(dc, 1, 2) != 0x00bada55 ||
        !ReleaseDC(window, dc)) return 14;
    if (!PostMessageW(window, FINISH, 0x1020304050607080ull, 9)) return 7;
    message event;
    if (PeekMessageW(&event, window, CHECK, CHECK, 0) ||
        !PeekMessageW(&event, window, FINISH, FINISH, 0) || event.message != FINISH) return 8;
    for (;;) {
        int result = GetMessageW(&event, 0, 0, 0);
        if (result < 0) return 9;
        if (!result) break;
        if (TranslateMessage(&event)) return 10;
        DispatchMessageW(&event);
        if (failure) return failure;
    }
    if (event.message != QUIT || event.w != 71 || stage != 8 || IsWindow(window)) return 11;
    if (!UnregisterClassW(cls.class_name, cls.instance)) return 12;
    if (!PRINT("GUI callbacks, paint and pixels OK\n")) return 13;
    return 0;
}
