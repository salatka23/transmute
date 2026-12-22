// Active and focus windows belong to the thread's message queue. The
// foreground window is the active window of one of the queues, and hiding or
// destroying the active window passes activation on.
#include "api.h"

typedef u64 (*wndproc)(handle,u32,u64,u64);
typedef struct {
    u32 style; wndproc proc; int class_extra, window_extra;
    handle instance, icon, cursor, background; const void *menu_name, *class_name;
} window_class;
typedef struct { handle window; u32 id; u64 wp, lp; u32 time; int x, y; } message;

IMPORT u16 RegisterClassW(const window_class*);
IMPORT handle CreateWindowExW(u32,const u16*,const u16*,u32,int,int,int,int,handle,handle,handle,handle);
IMPORT int DestroyWindow(handle);
IMPORT u64 DefWindowProcW(handle,u32,u64,u64);
IMPORT int ShowWindow(handle,int);
IMPORT handle GetActiveWindow(void);
IMPORT handle SetActiveWindow(handle);
IMPORT handle GetFocus(void);
IMPORT handle SetFocus(handle);
IMPORT handle GetForegroundWindow(void);
IMPORT int SetForegroundWindow(handle);
IMPORT handle SetCapture(handle);
IMPORT handle GetCapture(void);
IMPORT int ReleaseCapture(void);
IMPORT int AttachThreadInput(u32,u32,int);
IMPORT int EnableWindow(handle,int);
IMPORT int IsWindowEnabled(handle);
IMPORT int PeekMessageW(message*,handle,u32,u32,u32);
IMPORT u64 DispatchMessageW(const message*);
IMPORT u64 DialogBoxIndirectParamW(handle,const void*,handle,wndproc,u64);
IMPORT int EndDialog(handle,u64);
IMPORT handle GetDlgItem(handle,int);

enum { WM_SETFOCUS = 7, WM_KILLFOCUS = 8, WM_ACTIVATE = 6, WM_ACTIVATEAPP = 28, WM_INITDIALOG = 0x110, WM_TIMER = 0x113 };
#define OVERLAPPED 0x00cf0000u
#define VISIBLE 0x10000000u

static handle app, first, second, field, other, ready, go, leave;
static u32 main_thread, other_thread;
static volatile int other_state;
static u32 log[64], count;
static handle owner_at_end;

static int seen(u32 id) {
    int n = 0;
    for (u32 i = 0; i < count; ++i) n += log[i] == id;
    return n;
}
static u64 __stdcall proc(handle w, u32 id, u64 wp, u64 lp) {
    if (GetCurrentThreadId() == main_thread && count < 64 &&
        (id == WM_SETFOCUS || id == WM_KILLFOCUS || id == WM_ACTIVATE || id == WM_ACTIVATEAPP)) log[count++] = id;
    return DefWindowProcW(w, id, wp, lp);
}
static void pump(void) {
    message m;
    while (PeekMessageW(&m, 0, 0, 0, 1)) DispatchMessageW(&m);
}

// A second GUI thread with its own window.
static u32 worker(void* arg) {
    (void)arg;
    if (GetActiveWindow() || GetFocus()) { other_state = -1; SetEvent(ready); return 0; }
    other = CreateWindowExW(0, W("activation"), 0, OVERLAPPED | VISIBLE, 300, 10, 200, 100, 0, 0, app, 0);
    // The new window is active here; the first thread keeps its own state.
    other_state = other && GetActiveWindow() == other && GetFocus() == other ? 1 : -2;
    SetLastError(0);
    if (SetFocus(first) || GetLastError() != 5) other_state = -3; // a window of another queue
    if (GetFocus() != other) other_state = -4;
    SetEvent(ready);
    for (;;) {
        pump();
        if (!WaitForSingleObject(go, 1)) {
            // Attached: both threads see one focus window.
            other_state = GetFocus() == field && GetActiveWindow() == first ? 2 : -5;
            SetEvent(ready);
        }
        if (!WaitForSingleObject(leave, 1)) break;
    }
    DestroyWindow(other);
    return 0;
}

// A thread whose window is a child of the first thread's window. The two
// threads share their input from then on.
static handle guest;
static u32 lodger(void* arg) {
    (void)arg;
    guest = CreateWindowExW(0, W("activation"), 0, 0x40000000 | VISIBLE, 60, 5, 50, 20, first, 0, app, 0);
    other_state = guest && GetFocus() == field && GetActiveWindow() == first ? 3 : -6;
    if (SetFocus(guest) != field || GetFocus() != guest || GetActiveWindow() != first) other_state = -7;
    SetEvent(ready);
    while (WaitForSingleObject(leave, 1)) pump();
    DestroyWindow(guest);
    return 0;
}

static u64 __stdcall dialog(handle w, u32 id, u64 wp, u64 lp) {
    (void)wp; (void)lp;
    if (id == WM_INITDIALOG) return 1;
    if (id == WM_ACTIVATE && (u16)wp) owner_at_end = IsWindowEnabled(first) ? 0 : w;
    if (id == 0) return 0;
    if (id == 0x0401) {
        const int good = GetActiveWindow() == w && GetFocus() == GetDlgItem(w, 7);
        EndDialog(w, good ? 21 : 22);
        return 1;
    }
    return 0;
}
IMPORT int PostMessageW(handle,u32,u64,u64);
static u64 __stdcall dialog_start(handle w, u32 id, u64 wp, u64 lp) {
    if (id == WM_INITDIALOG) PostMessageW(w, 0x0401, 0, 0);
    return dialog(w, id, wp, lp);
}

static int run(void) {
    app = GetModuleHandleW(0);
    main_thread = GetCurrentThreadId();
    window_class k = {0};
    k.proc = proc; k.instance = app; k.class_name = W("activation");
    if (!RegisterClassW(&k)) return 1;
    if (GetActiveWindow() || GetFocus()) return 2;

    first = CreateWindowExW(0, k.class_name, 0, OVERLAPPED | VISIBLE, 10, 10, 200, 100, 0, 0, app, 0);
    field = CreateWindowExW(0, k.class_name, 0, 0x40000000 | VISIBLE, 5, 5, 50, 20, first, 0, app, 0);
    if (!first || !field) return 3;
    if (GetActiveWindow() != first || GetFocus() != first || GetForegroundWindow() != first) return 4;

    // Focus moves inside the active window without an activation message.
    count = 0;
    if (SetFocus(field) != first || GetFocus() != field || GetActiveWindow() != first || seen(WM_ACTIVATE)) return 5;
    if (seen(WM_KILLFOCUS) != 1 || seen(WM_SETFOCUS) != 1) return 6;

    // A second window becomes active. Focus on a child activates its top-level window.
    second = CreateWindowExW(0, k.class_name, 0, OVERLAPPED | VISIBLE, 10, 150, 200, 100, 0, 0, app, 0);
    if (GetActiveWindow() != second || GetFocus() != second) return 10;
    count = 0;
    if (SetFocus(field) != second || GetActiveWindow() != first || GetFocus() != field) return 11;
    if (seen(WM_ACTIVATE) != 2 || seen(WM_ACTIVATEAPP)) return 12; // both windows belong to this thread
    if (SetActiveWindow(second) != first || GetActiveWindow() != second || GetForegroundWindow() != second) return 13;

    // Hiding and destroying the active window activate the next one.
    ShowWindow(second, 0);
    if (GetActiveWindow() != first || GetForegroundWindow() != first) return 14;
    ShowWindow(second, 8); // SW_SHOWNA
    if (GetActiveWindow() != first) return 15;
    if (!SetForegroundWindow(second) || GetActiveWindow() != second) return 16;
    DestroyWindow(second);
    if (GetActiveWindow() != first) return 17;
    SetFocus(field);

    // Another thread has its own active, focus and capture windows.
    if (!(ready = CreateEventW(0,0,0,0)) || !(go = CreateEventW(0,0,0,0)) || !(leave = CreateEventW(0,0,0,0))) return 20;
    SetCapture(first);
    if (GetCapture() != first) return 21;
    count = 0;
    handle thread = CreateThread(0, 0, worker, 0, 0, &other_thread);
    if (!thread) return 22;
    while (WaitForSingleObject(ready, 1)) pump();
    if (other_state != 1) return 30 - other_state;
    pump();
    // The other thread's new window came to the foreground: this one is no longer active.
    if (GetForegroundWindow() != other || GetActiveWindow() || GetFocus()) return 40;
    if (seen(WM_ACTIVATE) != 1 || seen(WM_ACTIVATEAPP) < 1 || seen(WM_KILLFOCUS) != 1) return 41;
    if (!SetForegroundWindow(first)) return 42;
    pump();
    if (GetActiveWindow() != first || GetForegroundWindow() != first) return 43;
    SetFocus(field);
    ReleaseCapture();

    // Attached queues share the state until they are detached.
    if (AttachThreadInput(main_thread, main_thread, 1)) return 50;
    if (!AttachThreadInput(other_thread, main_thread, 1)) return 51;
    SetFocus(field);
    SetEvent(go);
    while (WaitForSingleObject(ready, 1)) pump();
    if (other_state != 2) return 60 - other_state;
    if (!AttachThreadInput(other_thread, main_thread, 0)) return 52;
    if (AttachThreadInput(other_thread, main_thread, 0)) return 53; // no longer attached
    SetEvent(leave);
    while (WaitForSingleObject(thread, 1)) pump();
    if (GetFocus() != field || GetActiveWindow() != first) return 54;

    if (!(thread = CreateThread(0, 0, lodger, 0, 0, &other_thread))) return 61;
    while (WaitForSingleObject(ready, 1)) pump();
    if (other_state != 3) return 60 - other_state;
    if (GetFocus() != guest || GetActiveWindow() != first) return 55;
    if (SetFocus(field) != guest || GetFocus() != field || SetFocus(guest) != field) return 56;
    SetFocus(field);
    SetEvent(leave);
    while (WaitForSingleObject(thread, 1)) pump();
    if (GetFocus() != field || GetActiveWindow() != first) return 57;

    // A modal dialog takes the focus to its first control and gives it back.
    static const struct {
        u32 style, extended; u16 items; short x, y, w, h; u16 menu, class_name, title;
        u32 item_style, item_extended; short ix, iy, iw, ih; u16 id, atom, class_id, text, extra;
    } layout __attribute__((aligned(4))) = {
        0x90c80000, 0, 1, 0, 0, 100, 50, 0, 0, 0,
        0x50010000, 0, 5, 5, 40, 12, 7, 0xffff, 0x80, 0, 0};
    if (DialogBoxIndirectParamW(app, &layout, first, dialog_start, 0) != 21) return 70;
    if (!owner_at_end || !IsWindowEnabled(first) || GetActiveWindow() != first || GetFocus() != field) return 71;

    // Disabling the focus window takes the focus away.
    EnableWindow(field, 0);
    if (GetFocus() == field) return 72;
    return DestroyWindow(first) && !GetActiveWindow() && !GetFocus() ? 0 : 73;
}

int entry(void) {
    const int code = run();
    if (code) return code;
    return PRINT("activation OK\n") ? 0 : 99;
}
