// Exercise a system EDIT child through the public Win64 window/message ABI.
// The saved bytes are UTF-16LE without a BOM and are verified a second time
// by the native integration test.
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
    u32 message;
    u64 w, l;
    u32 time;
    int x, y;
    u32 reserved;
} message;
IMPORT u16 RegisterClassExW(const window_class*);
IMPORT int UnregisterClassW(const u16*, handle);
IMPORT handle CreateWindowExW(u32, const u16*, const u16*, u32, int, int, int, int,
                              handle, handle, handle, handle);
IMPORT int DestroyWindow(handle);
IMPORT int IsWindow(handle);
IMPORT int UpdateWindow(handle);
IMPORT handle SetFocus(handle);
IMPORT handle GetFocus(void);
IMPORT handle GetDlgItem(handle, int);
IMPORT int GetDlgCtrlID(handle);
IMPORT handle GetParent(handle);
IMPORT int SetWindowTextW(handle, const u16*);
IMPORT int GetWindowTextW(handle, u16*, int);
IMPORT int GetWindowTextLengthW(handle);
IMPORT u64 DefWindowProcW(handle, u32, u64, u64);
IMPORT u64 SendMessageW(handle, u32, u64, u64);
IMPORT int PostMessageW(handle, u32, u64, u64);
IMPORT int GetMessageW(message*, handle, u32, u32);
IMPORT int TranslateMessage(const message*);
IMPORT u64 DispatchMessageW(const message*);
IMPORT handle GetDC(handle);
IMPORT int ReleaseDC(handle, handle);
IMPORT u32 GetPixel(handle, int, int);

enum { SETTEXT = 12, GETTEXT = 13, CHAR = 0x102, COMMAND = 0x111,
       GETSEL = 0xb0, SETSEL = 0xb1, GETMODIFY = 0xb8, SETMODIFY = 0xb9,
       GETLINECOUNT = 0xba, REPLACESEL = 0xc2, CANUNDO = 0xc6, UNDO = 0xc7,
       SETREADONLY = 0xcf, ID = 173 };
static const u16 expected[] = {'H','i',' ',0x03a9,0xd83d,0xde80,13,10,'F','X',0};
static const u16 keys[] = {0xd83d,0xde80,13,'F','Q',8,'X'};
static window_class cls;
static u32 focus_in, focus_out, changes, updates, bad;
static u16 buffer[64], reopened[64];
static const u16* const path = W("editor-\u03c0.txt");

static u64 frame_proc(handle window, u32 msg, u64 w, u64 l) {
    if (msg == COMMAND) {
        handle control = (handle)l;
        if ((u16)w != ID || GetDlgItem(window, ID) != control || GetDlgCtrlID(control) != ID) bad = 1;
        switch ((u16)(w >> 16)) {
        case 0x100: ++focus_in; break;
        case 0x200: ++focus_out; break;
        case 0x300:
            // Reenter the child during the synchronous parent notification.
            if (GetWindowTextLengthW(control) <= 0 || !updates) bad = 2;
            ++changes;
            break;
        case 0x400: ++updates; break;
        }
        return 0;
    }
    return DefWindowProcW(window, msg, w, l);
}

static handle make_edit(handle frame) {
    return CreateWindowExW(0, W("eDiT"), W(""), 0x50000004, 0, 0, 150, 60,
                           frame, (handle)ID, cls.instance, 0);
}

static int matches(const u16* s) {
    for (u32 i = 0; i < sizeof(expected)/2; ++i) if (s[i] != expected[i]) return 0;
    return 1;
}

int entry(void) {
    cls.size = sizeof(cls);
    cls.proc = frame_proc;
    cls.instance = GetModuleHandleW(0);
    cls.class_name = W("TransmuteEditHost");
    if (!RegisterClassExW(&cls)) return 1;
    handle frame = CreateWindowExW(0, cls.class_name, W("Editor"), 0x90000000, 4, 5, 160, 70,
                                  0, 0, cls.instance, 0);
    if (!frame) return 2;
    handle edit = make_edit(frame);
    if (!edit || GetParent(edit) != frame) return 3;
    SetFocus(frame);
    if (SetFocus(edit) != frame || GetFocus() != edit || focus_in != 1) return 4;
    if (!SetWindowTextW(edit, W("Hi old")) || changes || GetWindowTextLengthW(edit) != 6) return 5;
    SendMessageW(edit, SETSEL, 6, 3);
    u32 first = 0, last = 0;
    if (SendMessageW(edit, GETSEL, (u64)&first, (u64)&last) != 0x00060003 || first != 3 || last != 6)
        return 6;
    SendMessageW(edit, REPLACESEL, 1, (u64)W("\u03a9"));
    if (!SendMessageW(edit, CANUNDO, 0, 0) || !SendMessageW(edit, UNDO, 0, 0) ||
        GetWindowTextLengthW(edit) != 6) return 7;
    SendMessageW(edit, SETSEL, 3, (u64)-1);
    SendMessageW(edit, REPLACESEL, 0, (u64)W("\u03a9"));
    if (GetWindowTextLengthW(edit) != 4 || SendMessageW(edit, GETSEL, 0, 0) != 0x00040004) return 8;

    for (u32 i = 0; i < sizeof(keys)/2; ++i) if (!PostMessageW(edit, CHAR, keys[i], 1)) return 9;
    for (u32 i = 0; i < sizeof(keys)/2; ++i) {
        message event;
        if (GetMessageW(&event, frame, CHAR, CHAR) != 1 || event.window != edit ||
            event.message != CHAR || event.w != keys[i] || TranslateMessage(&event)) return 10;
        DispatchMessageW(&event);
    }
    if (!changes || changes > updates || bad || !SendMessageW(edit, GETMODIFY, 0, 0)) return 11;
    if (!SendMessageW(edit, SETREADONLY, 1, 0)) return 12;
    SendMessageW(edit, CHAR, '!', 1);
    if (GetWindowTextLengthW(edit) != 10 || SendMessageW(edit, GETLINECOUNT, 0, 0) != 2) return 13;
    if (SendMessageW(edit, GETTEXT, 4, (u64)buffer) != 3 || buffer[2] != ' ' || buffer[3]) return 14;
    if (SendMessageW(edit, GETTEXT, 64, (u64)buffer) != 10 || !matches(buffer)) return 15;
    if (!UpdateWindow(edit)) return 16;
    handle dc = GetDC(edit);
    if (!dc) return 17;
    int ink = 0;
    for (int y = 0; y < 24 && !ink; ++y)
        for (int x = 0; x < 20 && !ink; ++x) ink = GetPixel(dc, x, y) != 0x00ffffff;
    if (!ReleaseDC(edit, dc) || !ink) return 18;
    handle file = CreateFileW(path, 0x40000000, 0, 0, 2, 0x80, 0);
    u32 done;
    if (file == (handle)-1 || !WriteFile(file, buffer, 20, &done, 0) || done != 20 || !CloseHandle(file))
        return 19;
    SendMessageW(edit, SETMODIFY, 0, 0);
    if (SendMessageW(edit, GETMODIFY, 0, 0) || SetFocus(frame) != edit || focus_out != 1) return 20;
    if (!DestroyWindow(edit) || IsWindow(edit) || GetDlgItem(frame, ID)) return 21;

    file = CreateFileW(path, 0x80000000, 0, 0, 3, 0x80, 0);
    if (file == (handle)-1 || !ReadFile(file, reopened, sizeof(reopened), &done, 0) ||
        done != 20 || !CloseHandle(file) || !matches(reopened)) return 22;
    handle fresh = make_edit(frame);
    if (!fresh || !SendMessageW(fresh, SETTEXT, 0, (u64)reopened)) return 23;
    buffer[0] = 0;
    if (GetWindowTextW(fresh, buffer, 64) != 10 || !matches(buffer) || !UpdateWindow(fresh)) return 24;
    if (!DestroyWindow(frame) || IsWindow(fresh) || GetFocus() || bad) return 25;
    if (!UnregisterClassW(cls.class_name, cls.instance)) return 26;
    return PRINT("GUI Unicode edit, save and reopen OK\n") ? 0 : 27;
}
