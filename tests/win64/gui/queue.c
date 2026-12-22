// Message queue status and waits that combine kernel objects with input:
// GetQueueStatus classes, PostThreadMessage, MsgWaitForMultipleObjects(Ex)
// with handles, timers and cross-thread posts, and injected input.
#include "api.h"

typedef u64 (*wndproc)(handle,u32,u64,u64);
typedef struct {
    u32 style; wndproc proc; int class_extra, window_extra;
    handle instance, icon, cursor, background; const u16 *menu_name, *class_name;
} window_class;
typedef struct { handle window; u32 id; u64 w, l; u32 time; int x, y; u32 reserved; } message;
typedef struct { int left, top, right, bottom; } rect;
typedef struct { int x, y; } point;
typedef struct { u32 type, pad; union { struct { int dx, dy; u32 data, flags, time, pad2; u64 extra; } mouse;
                                       struct { u16 vk, scan; u32 flags, time, pad2; u64 extra; } key; } u; } input;
_Static_assert(sizeof(input) == 40, "INPUT");

IMPORT u16 RegisterClassW(const window_class*);
IMPORT handle CreateWindowExW(u32,const u16*,const u16*,u32,int,int,int,int,handle,handle,handle,handle);
IMPORT int DestroyWindow(handle);
IMPORT u64 DefWindowProcW(handle,u32,u64,u64);
IMPORT int PeekMessageW(message*,handle,u32,u32,u32);
IMPORT int PostMessageW(handle,u32,u64,u64);
IMPORT int TranslateMessage(const message*);
IMPORT int ShowWindow(handle,int);
IMPORT handle SetFocus(handle);
IMPORT int ValidateRect(handle,const rect*);
IMPORT int GetClientRect(handle,rect*);
IMPORT int ClientToScreen(handle,point*);
IMPORT int SetCursorPos(int,int);
IMPORT u64 SetTimer(handle,u64,u32,void*);
IMPORT int KillTimer(handle,u64);
IMPORT u32 MsgWaitForMultipleObjects(u32,const handle*,int,u32,u32);
IMPORT u32 MsgWaitForMultipleObjectsEx(u32,const handle*,u32,u32,u32);
IMPORT int PostThreadMessageW(u32,u32,u64,u64);
IMPORT u32 GetQueueStatus(u32);
IMPORT int GetInputState(void);
IMPORT int ReplyMessage(u64);
IMPORT int AttachThreadInput(u32,u32,int);
IMPORT void keybd_event(u8,u8,u32,u64);
IMPORT void mouse_event(u32,u32,u32,u32,u64);
IMPORT u32 SendInput(u32,const input*,int);

enum { QS_KEY = 1, QS_MOUSEBUTTON = 4, QS_POSTMESSAGE = 8, QS_TIMER = 0x10, QS_ALLPOSTMESSAGE = 0x100, QS_ALLINPUT = 0x4ff,
       WM_USER = 0x400, PM_REMOVE = 1, TIMEOUT = 258, INPUTAVAILABLE = 4 };
static window_class cls;
static handle main_window, posted_event;
static u32 main_thread;

static u64 __stdcall proc(handle h, u32 id, u64 w, u64 l) { return DefWindowProcW(h, id, w, l); }

static void drain(void) {
    message m;
    while (PeekMessageW(&m, 0, 0, 0, PM_REMOVE)) {}
}

static u32 __stdcall signaller(void* event) {
    for (volatile int spin = 0; spin < 2000000; ++spin) {}
    SetEvent(event);
    return 0;
}

static u32 __stdcall poster(void* unused) {
    (void)unused;
    WaitForSingleObject(posted_event, 0xffffffff);
    return PostThreadMessageW(main_thread, WM_USER + 7, 70, 71) ? 0 : 1;
}

int entry(void) {
    cls.proc = proc;
    cls.class_name = W("QueueTest");
    if (!RegisterClassW(&cls)) return 1;
    main_window = CreateWindowExW(0, W("QueueTest"), W("Queue"), 0x10cf0000, 10, 10, 200, 150, 0, 0, 0, 0);
    if (!main_window) return 2;
    ShowWindow(main_window, 5);
    SetFocus(main_window);
    ValidateRect(main_window, 0);
    drain();
    main_thread = GetCurrentThreadId();

    // GetQueueStatus: the high word is what is queued, the low word what
    // arrived since the last status, GetMessage or PeekMessage.
    if (GetQueueStatus(QS_ALLINPUT) & 0xffff) return 3;
    if (!PostMessageW(main_window, WM_USER, 1, 2)) return 4;
    if (GetQueueStatus(QS_POSTMESSAGE) != ((QS_POSTMESSAGE << 16) | QS_POSTMESSAGE)) return 5;
    if (GetQueueStatus(QS_POSTMESSAGE) != (QS_POSTMESSAGE << 16)) return 6;
    if (GetQueueStatus(0x80000000u) || GetLastError() != 1004) return 7; // ERROR_INVALID_FLAGS

    // Without MWMO_INPUTAVAILABLE only new input wakes the wait.
    message m;
    if (!PeekMessageW(&m, 0, 0, 0, 0) || m.id != WM_USER) return 8;
    if (MsgWaitForMultipleObjectsEx(0, 0, 0, QS_POSTMESSAGE, 0) != TIMEOUT) return 9;
    if (MsgWaitForMultipleObjectsEx(0, 0, 0, QS_POSTMESSAGE, INPUTAVAILABLE) != 0) return 10;
    drain();

    // Thread messages have no window; only queue-owning threads accept them.
    if (!PostThreadMessageW(main_thread, WM_USER + 1, 5, 6)) return 11;
    if (!PeekMessageW(&m, (handle)-1, 0, 0, PM_REMOVE) || m.window || m.id != WM_USER + 1 || m.w != 5 || m.l != 6) return 12;
    if (PostThreadMessageW(main_thread + 999, WM_USER, 0, 0) || GetLastError() != 1444) return 13;

    // Kernel objects: a signalled handle wins, then queue input, then timeout.
    handle ready = CreateEventW(0, 1, 1, 0), idle = CreateEventW(0, 1, 0, 0);
    if (!ready || !idle) return 14;
    handle pair[2] = {idle, ready};
    if (MsgWaitForMultipleObjects(2, pair, 0, 100, QS_ALLINPUT) != 1) return 15;
    if (MsgWaitForMultipleObjects(1, &idle, 0, 0, QS_POSTMESSAGE) != TIMEOUT) return 16;
    PostMessageW(main_window, WM_USER + 2, 0, 0);
    if (MsgWaitForMultipleObjects(1, &idle, 0, 100, QS_POSTMESSAGE) != 1) return 17;
    // Event loops commonly wait for QS_ALLINPUT | QS_ALLPOSTMESSAGE.
    if (MsgWaitForMultipleObjectsEx(1, &idle, 0, QS_ALLINPUT | QS_ALLPOSTMESSAGE, INPUTAVAILABLE) != 1) return 41;
    if (MsgWaitForMultipleObjects(1, &idle, 0, 100, QS_KEY) != TIMEOUT) return 18;
    drain();
    if (MsgWaitForMultipleObjects(1, &idle, 0, 20, QS_ALLINPUT) != TIMEOUT) return 19;

    // Another thread signals a handle while the GUI thread waits.
    handle worker = CreateThread(0, 0, signaller, idle, 0, 0);
    if (!worker || MsgWaitForMultipleObjects(1, &idle, 0, 5000, QS_POSTMESSAGE) != 0) return 20;
    WaitForSingleObject(worker, 0xffffffff);
    CloseHandle(worker);

    // A thread message from a worker wakes a handle-less wait.
    posted_event = CreateEventW(0, 1, 0, 0);
    worker = CreateThread(0, 0, poster, 0, 0, 0);
    if (!worker) return 21;
    SetEvent(posted_event);
    if (MsgWaitForMultipleObjectsEx(0, 0, 5000, QS_POSTMESSAGE, 0) != 0) return 22;
    if (!PeekMessageW(&m, 0, 0, 0, PM_REMOVE) || m.window || m.id != WM_USER + 7 || m.w != 70) return 23;
    u32 code = 1;
    WaitForSingleObject(worker, 0xffffffff);
    if (!GetExitCodeThread(worker, &code) || code) return 24;
    CloseHandle(worker);

    // Timers are queue input once due.
    if (!SetTimer(main_window, 9, 10, 0)) return 25;
    if (MsgWaitForMultipleObjects(0, 0, 0, 2000, QS_TIMER) != 0) return 26;
    if (!PeekMessageW(&m, main_window, 0x113, 0x113, PM_REMOVE) || m.w != 9) return 27;
    KillTimer(main_window, 9);
    drain();

    // Injected keyboard input goes to the focus window and translates.
    keybd_event('A', 0, 0, 0);
    if (!GetInputState() || !(GetQueueStatus(QS_KEY) >> 16)) return 28;
    if (!PeekMessageW(&m, 0, 0, 0, PM_REMOVE) || m.window != main_window || m.id != 0x100 || m.w != 'A') return 29;
    TranslateMessage(&m);
    if (!PeekMessageW(&m, 0, 0, 0, PM_REMOVE) || m.id != 0x102 || m.w != 'a') return 30;
    keybd_event('A', 0, 2, 0);
    if (!PeekMessageW(&m, 0, 0, 0, PM_REMOVE) || m.id != 0x101 || !(m.l >> 31)) return 31;
    input in[2];
    for (int i = 0; i < 2; ++i) { in[i].type = 1; in[i].u.key.vk = 0; in[i].u.key.scan = 0x3a9; in[i].u.key.flags = 4; in[i].u.key.time = 0; in[i].u.key.extra = 0; }
    in[1].u.key.flags = 4 | 2;
    if (SendInput(2, in, sizeof(input)) != 2) return 32;
    if (!PeekMessageW(&m, 0, 0, 0, PM_REMOVE) || m.id != 0x100 || m.w != 0xe7) return 33;
    TranslateMessage(&m);
    if (!PeekMessageW(&m, 0, 0x102, 0x102, PM_REMOVE) || m.w != 0x3a9) return 34;
    drain();
    if (SendInput(1, in, 39) || GetLastError() != 87) return 35;

    // Injected mouse buttons go to the window under the pointer.
    point centre = {50, 40};
    ClientToScreen(main_window, &centre);
    SetCursorPos(centre.x, centre.y);
    drain();
    mouse_event(2 | 4, 0, 0, 0, 0);
    if (!(GetQueueStatus(QS_MOUSEBUTTON) >> 16)) return 36;
    if (!PeekMessageW(&m, 0, 0, 0, PM_REMOVE) || m.window != main_window || m.id != 0x201 || m.w != 1 ||
        (m.l & 0xffff) != 50 || (m.l >> 16) != 40) return 37;
    if (!PeekMessageW(&m, 0, 0, 0, PM_REMOVE) || m.id != 0x202 || m.w) return 38;
    drain();

    if (ReplyMessage(0) || AttachThreadInput(main_thread, main_thread + 1, 1)) return 39;
    if (MsgWaitForMultipleObjectsEx(0, 0, 0, 0x80000000u, 0) != 0xffffffffu || GetLastError() != 87) return 40;
    CloseHandle(ready); CloseHandle(idle); CloseHandle(posted_event);
    if (!DestroyWindow(main_window)) return 41;
    return PRINT("GUI message queue waits OK\n") ? 0 : 42;
}
