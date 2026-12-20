// The runner supplies two UTF-16 units, a menu id and a close request.
// Neither the editor nor its owner posts these messages to itself.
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
    handle window;
    u32 id;
    u64 w, l;
    u32 time;
    int x, y;
    u32 reserved;
} message;
IMPORT u16 RegisterClassExW(const window_class*);
IMPORT handle CreateWindowExW(u32, const u16*, const u16*, u32, int, int, int, int,
                              handle, handle, handle, handle);
IMPORT int ShowWindow(handle, int);
IMPORT handle SetFocus(handle);
IMPORT int GetWindowTextW(handle, u16*, int);
IMPORT int GetWindowTextLengthW(handle);
IMPORT u64 DefWindowProcW(handle, u32, u64, u64);
IMPORT int PostMessageW(handle, u32, u64, u64);
IMPORT void PostQuitMessage(int);
IMPORT int PeekMessageW(message*, handle, u32, u32, u32);
IMPORT int GetMessageW(message*, handle, u32, u32);
IMPORT u64 DispatchMessageW(const message*);

enum { CREATE = 1, DESTROY = 2, PAINT = 15, CLOSE = 16, CHAR = 0x102, COMMAND = 0x111,
       APP = 0x8000, SAVE = 0x501 };
static handle editor, hidden;
static window_class cls;
static int saved;

static int drain_paints(void) {
    message msg;
    for (int i = 0; i < 8; ++i) {
        if (!PeekMessageW(&msg, 0, PAINT, PAINT, 1)) return 1;
        DispatchMessageW(&msg);
    }
    return 0;
}

static int save(void) {
    u16 text[8], readback[8];
    u32 done;
    if (GetWindowTextLengthW(hidden) || GetWindowTextW(editor, text, 8) != 2 ||
        text[0] != 'A' || text[1] != 0x3a9 || text[2]) return 0;
    const u16* path = W("scripted.txt");
    handle file = CreateFileW(path, 0x40000000, 0, 0, 2, 0x80, 0);
    if (file == (handle)-1 || !WriteFile(file, text, 4, &done, 0) || done != 4 ||
        !CloseHandle(file)) return 0;
    file = CreateFileW(path, 0x80000000, 0, 0, 3, 0x80, 0);
    return file != (handle)-1 && ReadFile(file, readback, sizeof(readback), &done, 0) &&
        done == 4 && CloseHandle(file) && readback[0] == 'A' && readback[1] == 0x3a9;
}

static u64 frame_proc(handle window, u32 id, u64 w, u64 l) {
    if (id == CREATE) {
        editor = CreateWindowExW(0, W("EDIT"), W(""), 0x50000000, 0, 0, 100, 24,
                                 window, (handle)1, cls.instance, 0);
        hidden = CreateWindowExW(0, W("EDIT"), W(""), 0x40000000, 0, 0, 100, 24,
                                 window, (handle)2, cls.instance, 0);
        // Visible styles are already set during WM_CREATE. A nested idle
        // pump here must wait until the entire owner has finished creation.
        message msg;
        return !editor || !hidden || !drain_paints() || PeekMessageW(&msg, 0, 0, 0, 0) ? (u64)-1 : 0;
    }
    if (id == COMMAND && w == SAVE && !l) {
        saved = saved ? -1 : save();
        return 0;
    }
    if (id == DESTROY) PostQuitMessage(0);
    return DefWindowProcW(window, id, w, l);
}

int entry(void) {
    cls.size = sizeof(cls);
    cls.proc = frame_proc;
    cls.instance = GetModuleHandleW(0);
    cls.class_name = W("ScriptOwner");
    if (!RegisterClassExW(&cls)) return 1;
    handle frame = CreateWindowExW(0, cls.class_name, W("Editor"), 0x90000000, 4, 5, 120, 40,
                                   0, 0, cls.instance, 0);
    if (!frame) return 2;
    message msg;
    ShowWindow(frame, 0);
    if (PeekMessageW(&msg, 0, 0, 0, 0)) return 3;
    ShowWindow(frame, 1);
    SetFocus(editor);
    if (!PostMessageW(frame, APP, 0, 0) || GetMessageW(&msg, 0, 0, 0) != 1 || msg.id != APP ||
        msg.window != frame || !drain_paints()) return 4;
    if (PeekMessageW(&msg, editor, 0, 0, 0) || PeekMessageW(&msg, 0, CHAR, CHAR, 0) ||
        PeekMessageW(&msg, 0, 0, 0, 0x00080000)) return 5;
    if (!PeekMessageW(&msg, 0, 0, 0, 0) || msg.id != CHAR ||
        msg.window != editor || msg.w != 'A' || msg.l != 1) return 6;
    u32 time = msg.time;
    if (PeekMessageW(&msg, editor, 0, 0, 0) || !PeekMessageW(&msg, 0, 0, 0, 0) ||
        msg.time != time || msg.w != 'A') return 7;
    // Confirm each event is ready before blocking. Missing input fails the
    // test immediately, including when a selector stops matching.
    for (int i = 0; i < 4; ++i) {
        if (!drain_paints() || !PeekMessageW(&msg, 0, 0, 0, 0)) return 8;
        if (i & 1) {
            if (!PeekMessageW(&msg, 0, 0, 0, 1)) return 9;
        } else if (GetMessageW(&msg, 0, 0, 0) != 1) return 10;
        if (i < 2 && (msg.id != CHAR || msg.window != editor ||
                      msg.w != (i ? 0x3a9 : 'A') || msg.l != 1)) return 11;
        if (i == 2 && (msg.id != COMMAND || msg.window != frame || msg.w != SAVE || msg.l)) return 12;
        if (i == 3 && (msg.id != CLOSE || msg.window != frame || msg.w || msg.l)) return 13;
        DispatchMessageW(&msg);
    }
    if (saved != 1 || !PeekMessageW(&msg, 0, 0, 0, 0) || GetMessageW(&msg, 0, 0, 0) ||
        msg.id != 18 || msg.w) return 14;
    return PRINT("GUI scripted edit and save OK\n") ? 0 : 15;
}
