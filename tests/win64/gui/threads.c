// The USER32 threading model: each thread has its own queue, a window
// belongs to the thread that created it, and messages sent to a window of
// another thread run in that thread while the sender waits. Covers worker
// windows, cross-thread, nested and re-entrant SendMessage, ReplyMessage,
// InSendMessage(Ex), SendMessageTimeout on a busy thread, SendNotifyMessage,
// SendMessageCallback, PostThreadMessage, per-thread timers, message-only
// windows and a thread that exits while it owns windows.
#include "api.h"

typedef u64 (*wndproc)(handle,u32,u64,u64);
typedef struct {
    u32 style; wndproc proc; int class_extra, window_extra;
    handle instance, icon, cursor, background; const u16 *menu_name, *class_name;
} window_class;
typedef struct { handle window; u32 id; u64 w, l; u32 time; int x, y; u32 reserved; } message;
typedef void (*sendasyncproc)(handle,u32,u64,u64);

IMPORT u16 RegisterClassW(const window_class*);
IMPORT handle CreateWindowExW(u32,const u16*,const u16*,u32,int,int,int,int,handle,handle,handle,handle);
IMPORT int DestroyWindow(handle);
IMPORT int IsWindow(handle);
IMPORT u64 DefWindowProcW(handle,u32,u64,u64);
IMPORT int GetMessageW(message*,handle,u32,u32);
IMPORT int PeekMessageW(message*,handle,u32,u32,u32);
IMPORT u64 DispatchMessageW(const message*);
IMPORT u64 SendMessageW(handle,u32,u64,u64);
IMPORT int PostMessageW(handle,u32,u64,u64);
IMPORT u64 SendMessageTimeoutW(handle,u32,u64,u64,u32,u32,u64*);
IMPORT int SendNotifyMessageW(handle,u32,u64,u64);
IMPORT int SendMessageCallbackW(handle,u32,u64,u64,sendasyncproc,u64);
IMPORT int InSendMessage(void);
IMPORT u32 InSendMessageEx(void*);
IMPORT int ReplyMessage(u64);
IMPORT int PostThreadMessageW(u32,u32,u64,u64);
IMPORT u32 MsgWaitForMultipleObjectsEx(u32,const handle*,u32,u32,u32);
IMPORT u64 SetTimer(handle,u64,u32,void*);
IMPORT int KillTimer(handle,u64);
IMPORT u32 GetWindowThreadProcessId(handle,u32*);
IMPORT handle FindWindowW(const u16*,const u16*);
IMPORT handle FindWindowExW(handle,handle,const u16*,const u16*);
IMPORT u32 GetQueueStatus(u32);
IMPORT void Sleep(u32);
IMPORT u64 GetTickCount64(void);

enum { WM_DESTROY = 2, WM_NCDESTROY = 0x82, WM_QUIT = 0x12, WM_TIMER = 0x113, WM_USER = 0x400, PM_REMOVE = 1,
       QS_SENDMESSAGE = 0x40, QS_ALLINPUT = 0x4ff, SMTO_NORMAL = 0, SMTO_BLOCK = 1,
       ISMEX_SEND = 1, ISMEX_NOTIFY = 2, ISMEX_CALLBACK = 4, ISMEX_REPLIED = 8 };
enum { PLAIN = WM_USER + 1, BOUNCE, REPLY_EARLY, BUSY, NOTIFY, CALLBACK, START_TIMERS,
       THREAD_POST, BACK = WM_USER + 20 };
#define HWND_MESSAGE ((handle)(long long)-3)

static const u16* class_name = W("TransmuteThreads");
static handle app, main_window, worker_window, message_window, quitter_window;
static u32 main_tid, worker_tid, quitter_tid;
static handle ready, busy, release, replied, notified, timed, posted, called;
static volatile u32 replied_flags, notify_flags, callback_flags, destroyed_in, timer_ticks,
    thread_timer, thread_post, callback_result, bad;

static u64 __stdcall proc(handle w, u32 id, u64 wp, u64 lp) {
    const u32 me = GetCurrentThreadId();
    switch (id) {
    case PLAIN:
        // A sent message runs in the thread that owns the window.
        if (me != GetWindowThreadProcessId(w, 0)) bad |= 1;
        if (me != main_tid && (!InSendMessage() || InSendMessageEx(0) != ISMEX_SEND)) bad |= 2;
        return wp * 2;
    case BOUNCE:
        // Send back to the main thread, which is waiting in SendMessage
        // for this very call and must answer it.
        return SendMessageW(main_window, BACK, wp, 0) + 1;
    case BACK:
        if (me != main_tid || !InSendMessage()) bad |= 4;
        // Re-enter the worker, which is itself waiting on this thread.
        return wp + SendMessageW(worker_window, PLAIN, 5, 0);
    case REPLY_EARLY:
        if (!ReplyMessage(77)) bad |= 8;
        replied_flags = InSendMessageEx(0);
        if (!InSendMessage()) bad |= 8; // still a message from another thread
        SetEvent(replied);
        return 1234;
    case BUSY:
        // Not pumping: messages sent to this thread wait.
        if (!SetEvent(busy) || WaitForSingleObject(release, 10000)) bad |= 16;
        return 0;
    case NOTIFY:
        notify_flags = me == worker_tid && InSendMessage() ? InSendMessageEx(0) : 0xdead;
        // A notification can be answered too, though nobody waits.
        if (!ReplyMessage(0) || InSendMessageEx(0) != (ISMEX_NOTIFY | ISMEX_REPLIED)) bad |= 256;
        SetEvent(notified);
        return 5;
    case CALLBACK:
        callback_flags = me == worker_tid ? InSendMessageEx(0) : 0xdead;
        return 99;
    case START_TIMERS:
        thread_timer = (u32)SetTimer(0, 0, 10, 0);
        return thread_timer != 0;
    case WM_TIMER:
        if (me != worker_tid || wp != 1) bad |= 32;
        if (++timer_ticks == 2) {
            KillTimer(w, 1);
            SetEvent(timed);
        }
        return 0;
    case WM_DESTROY:
        // Not sent when the owning thread exits; WM_NCDESTROY still is.
        if (w == worker_window) bad |= 512;
        return 0;
    case WM_NCDESTROY:
        if (w == worker_window) destroyed_in = me;
        return 0;
    }
    return DefWindowProcW(w, id, wp, lp);
}

static void __stdcall answered(handle w, u32 id, u64 data, u64 result) {
    if (GetCurrentThreadId() != main_tid || w != worker_window || id != CALLBACK || data != 0x1234) bad |= 64;
    callback_result = (u32)result;
    SetEvent(called);
}

// Wait for an event while answering messages sent to this thread.
static int pump_until(handle event) {
    for (;;) {
        const u32 r = MsgWaitForMultipleObjectsEx(1, &event, 5000, QS_ALLINPUT, 0);
        if (r == 0) return 1;
        if (r != 1) return 0;
        message m;
        while (PeekMessageW(&m, 0, 0, 0, PM_REMOVE)) DispatchMessageW(&m);
    }
}

static u32 __stdcall worker(void* unused) {
    (void)unused;
    worker_tid = GetCurrentThreadId();
    worker_window = CreateWindowExW(0, class_name, W("worker"), 0, 0, 0, 40, 30, 0, 0, app, 0);
    message_window = CreateWindowExW(0, class_name, W("only"), 0, 0, 0, 0, 0, HWND_MESSAGE, 0, app, 0);
    if (!worker_window || !message_window || !SetEvent(ready)) return 100;
    message m;
    int got;
    while ((got = GetMessageW(&m, 0, 0, 0)) > 0) {
        if (!m.window && m.id == THREAD_POST) {
            thread_post = (u32)m.w;
            SetEvent(posted);
        } else if (!m.window && m.id == WM_TIMER) {
            if (m.w != thread_timer || !KillTimer(0, m.w)) bad |= 128;
            thread_timer = 0;
        }
        DispatchMessageW(&m);
    }
    // Exit without destroying either window: the system does it.
    return got == 0 ? (u32)m.w : 101;
}

// A thread that owns a window but never retrieves messages, then exits.
static u32 __stdcall quitter(void* unused) {
    (void)unused;
    quitter_tid = GetCurrentThreadId();
    quitter_window = CreateWindowExW(0, class_name, W("quitter"), 0, 0, 0, 20, 20, 0, 0, app, 0);
    if (!quitter_window || !SetEvent(ready)) return 1;
    Sleep(100);
    return 0;
}

static int run(void) {
    app = GetModuleHandleW(0);
    main_tid = GetCurrentThreadId();
    window_class cls = {0, proc, 0, 0, app, 0, 0, 0, 0, class_name};
    if (!RegisterClassW(&cls)) return 1;
    main_window = CreateWindowExW(0, class_name, W("main"), 0, 0, 0, 40, 30, 0, 0, app, 0);
    ready = CreateEventW(0, 0, 0, 0); release = CreateEventW(0, 0, 0, 0);
    replied = CreateEventW(0, 0, 0, 0); notified = CreateEventW(0, 0, 0, 0);
    timed = CreateEventW(0, 0, 0, 0); posted = CreateEventW(0, 0, 0, 0);
    called = CreateEventW(0, 0, 0, 0); busy = CreateEventW(0, 0, 0, 0);
    if (!main_window || !ready || !busy || !release || !replied || !notified || !timed || !posted || !called) return 2;

    // Windows created by a worker belong to it.
    handle thread = CreateThread(0, 0, worker, 0, 0, 0);
    if (!thread || WaitForSingleObject(ready, 5000)) return 3;
    if (GetWindowThreadProcessId(worker_window, 0) != worker_tid || worker_tid == main_tid ||
        GetWindowThreadProcessId(message_window, 0) != worker_tid ||
        GetWindowThreadProcessId(main_window, 0) != main_tid) return 4;
    SetLastError(0);
    if (DestroyWindow(worker_window) || GetLastError() != 5 || !IsWindow(worker_window)) return 5;

    // SendMessage runs the procedure in the owner thread.
    if (InSendMessage() || InSendMessageEx(0) != 0) return 6;
    if (SendMessageW(worker_window, PLAIN, 21, 0) != 42) return 7;
    // Nested and re-entrant: worker -> main -> worker while both wait.
    if (SendMessageW(worker_window, BOUNCE, 3, 0) != 3 + 10 + 1) return 8;
    // ReplyMessage releases the sender before the procedure returns.
    if (SendMessageW(worker_window, REPLY_EARLY, 0, 0) != 77 || WaitForSingleObject(replied, 5000) ||
        replied_flags != (ISMEX_SEND | ISMEX_REPLIED)) return 9;

    // A busy receiver: SendMessageTimeout gives up with ERROR_TIMEOUT.
    if (!PostMessageW(worker_window, BUSY, 0, 0) || WaitForSingleObject(busy, 5000)) return 10;
    u64 result = 0;
    const u64 start = GetTickCount64();
    SetLastError(0);
    if (SendMessageTimeoutW(worker_window, PLAIN, 1, 0, SMTO_NORMAL, 60, &result) || GetLastError() != 1460)
        return 11;
    const u64 waited = GetTickCount64() - start;
    if (waited < 40 || waited > 3000) return 12;
    if (!SetEvent(release)) return 13;
    if (!SendMessageTimeoutW(worker_window, PLAIN, 4, 0, SMTO_BLOCK, 5000, &result) || result != 8) return 14;
    // A posted message for the worker's window is not in this queue.
    if (!PostMessageW(worker_window, WM_USER + 30, 0, 0)) return 15;
    message m;
    if (PeekMessageW(&m, 0, 0, 0, PM_REMOVE)) return 16;

    // Thread messages go to the named thread's queue.
    if (!PostThreadMessageW(worker_tid, THREAD_POST, 55, 0) || WaitForSingleObject(posted, 5000) ||
        thread_post != 55) return 17;

    // SendNotifyMessage returns at once; SendMessageCallback reports the
    // result to this thread while it retrieves messages.
    if (!SendNotifyMessageW(worker_window, NOTIFY, 0, 0) || WaitForSingleObject(notified, 5000) ||
        notify_flags != ISMEX_NOTIFY) return 18;
    if (!SendMessageCallbackW(worker_window, CALLBACK, 0, 0, answered, 0x1234) || !pump_until(called) ||
        callback_result != 99 || callback_flags != ISMEX_CALLBACK) return 19;

    // A window timer fires in the window's thread, whichever thread set
    // it; a thread timer fires in the thread that set it.
    if (SetTimer(worker_window, 1, 10, 0) != 1) return 20;
    if (SendMessageW(worker_window, START_TIMERS, 0, 0) != 1 || WaitForSingleObject(timed, 5000)) return 21;
    for (int spin = 0; thread_timer && spin < 500; ++spin) Sleep(10);
    if (thread_timer || timer_ticks != 2 || KillTimer(worker_window, 1)) return 22;
    if (PeekMessageW(&m, 0, WM_TIMER, WM_TIMER, PM_REMOVE)) return 23;

    // Message-only windows: found only under HWND_MESSAGE, reachable from
    // any thread, and creatable on this one too.
    if (FindWindowExW(HWND_MESSAGE, 0, class_name, W("only")) != message_window ||
        FindWindowW(class_name, W("only")) || FindWindowExW(HWND_MESSAGE, 0, class_name, W("worker"))) return 24;
    if (SendMessageW(message_window, PLAIN, 2, 0) != 4) return 25;
    handle mine = CreateWindowExW(0, class_name, W("mine"), 0, 0, 0, 0, 0, HWND_MESSAGE, 0, app, 0);
    if (!mine || SendMessageW(mine, PLAIN, 3, 0) != 6 || !DestroyWindow(mine)) return 26;

    // A thread that exits destroys its windows, in that thread, with
    // WM_NCDESTROY alone.
    if (!PostThreadMessageW(worker_tid, WM_QUIT, 7, 0) || WaitForSingleObject(thread, 5000)) return 27;
    u32 status = 0;
    if (!GetExitCodeThread(thread, &status) || status != 7 || !CloseHandle(thread)) return 28;
    if (IsWindow(worker_window) || IsWindow(message_window) || destroyed_in != worker_tid) return 29;
    SetLastError(0);
    if (PostThreadMessageW(worker_tid, THREAD_POST, 1, 0) || GetLastError() != 1444) return 30;
    SetLastError(0);
    if (SendMessageW(worker_window, PLAIN, 1, 0) || GetLastError() != 1400) return 31;

    // A sender waiting on a thread that exits without answering gets 0.
    thread = CreateThread(0, 0, quitter, 0, 0, 0);
    if (!thread || WaitForSingleObject(ready, 5000)) return 32;
    if (SendMessageW(quitter_window, PLAIN, 1, 0) != 0) return 33;
    if (WaitForSingleObject(thread, 5000) || !CloseHandle(thread) || IsWindow(quitter_window)) return 34;
    if (GetQueueStatus(QS_SENDMESSAGE) & QS_SENDMESSAGE) return 35;

    if (bad) return 40 + (int)bad;
    return DestroyWindow(main_window) ? 0 : 36;
}

int entry(void) {
    const int code = run();
    if (code) return code;
    return PRINT("GUI threads OK\n") ? 0 : 99;
}
