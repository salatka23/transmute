// Built-in window classes have real window procedures. A program may take
// the address from GetClassInfo or GetWindowLongPtr and call it directly,
// without CallWindowProc, to superclass or subclass a control. Also checks
// that asking a tab control or toolbar a question does not repaint it.
#include "api.h"

typedef u64 (*wndproc)(handle,u32,u64,u64);
typedef struct {
    u32 style; wndproc proc; int class_extra, window_extra;
    handle instance, icon, cursor, background; const void *menu_name, *class_name;
} window_class;
typedef struct { u32 size, classes; } common_controls;

IMPORT u16 RegisterClassW(const window_class*);
IMPORT int GetClassInfoW(handle,const u16*,window_class*);
IMPORT int GetClassInfoA(handle,const char*,window_class*);
IMPORT handle CreateWindowExW(u32,const u16*,const u16*,u32,int,int,int,int,handle,handle,handle,handle);
IMPORT int DestroyWindow(handle);
IMPORT u64 DefWindowProcW(handle,u32,u64,u64);
IMPORT u64 SendMessageW(handle,u32,u64,u64);
IMPORT u64 SendMessageA(handle,u32,u64,u64);
IMPORT u64 CallWindowProcW(wndproc,handle,u32,u64,u64);
IMPORT u64 CallWindowProcA(wndproc,handle,u32,u64,u64);
IMPORT u64 GetWindowLongPtrW(handle,int);
IMPORT u64 GetWindowLongPtrA(handle,int);
IMPORT u64 SetWindowLongPtrW(handle,int,u64);
IMPORT int SetWindowTextW(handle,const u16*);
IMPORT int GetWindowTextW(handle,u16*,int);
IMPORT int GetWindowTextA(handle,char*,int);
IMPORT int GetWindowRect(handle,int*);
IMPORT int GetUpdateRect(handle,int*,int);
IMPORT int UpdateWindow(handle);
IMPORT int InitCommonControlsEx(const common_controls*);

enum { WM_SETTEXT = 12, WM_GETTEXT = 13, WM_COMMAND = 0x111, WM_USER = 0x400 };

static handle app, top;
static wndproc original, subclassed;
static u32 seen, clicks;

static int same(const u16* a, const u16* b) {
    while (*a && *a == *b) ++a, ++b;
    return *a == *b;
}
static int same8(const char* a, const char* b) {
    while (*a && *a == *b) ++a, ++b;
    return *a == *b;
}

static u64 __stdcall parent_proc(handle w, u32 id, u64 wp, u64 lp) {
    if (id == WM_COMMAND && !(wp >> 16)) ++clicks;
    return DefWindowProcW(w, id, wp, lp);
}
// The superclass: a direct call, not CallWindowProc.
static u64 __stdcall super_proc(handle w, u32 id, u64 wp, u64 lp) {
    ++seen;
    return original(w, id, wp, lp);
}
static u64 __stdcall sub_proc(handle w, u32 id, u64 wp, u64 lp) {
    ++seen;
    return subclassed(w, id, wp, lp);
}

static handle superclass(const u16* base, const u16* name, u32 style, int height) {
    window_class c;
    if (!GetClassInfoW(0, base, &c) || !c.proc) return 0;
    original = c.proc;
    c.proc = super_proc;
    c.instance = app;
    c.class_name = name;
    c.style &= ~0x4000u; // CS_GLOBALCLASS
    if (!RegisterClassW(&c)) return 0;
    seen = 0;
    return CreateWindowExW(0, name, W("text"), style | 0x50000000, 0, 0, 120, height, top, (handle)7, app, 0);
}

static int run(void) {
    app = GetModuleHandleW(0);
    const window_class c = { .proc = parent_proc, .instance = app, .class_name = W("TransmuteSuper") };
    const common_controls all = { sizeof(all), 0xffff };
    if (!RegisterClassW(&c) || !InitCommonControlsEx(&all) || !LoadLibraryW(W("riched20.dll")) ||
        !(top = CreateWindowExW(0, c.class_name, W("top"), 0x10000000, 0, 0, 300, 200, 0, 0, app, 0))) return 1;

    // Every class has its own procedure, and an ANSI one that differs.
    static const u16* const classes[] = {
        W("Button"), W("Edit"), W("Static"), W("ListBox"), W("ScrollBar"), W("ComboBox"), W("#32770"), W("MDIClient"),
        W("msctls_statusbar32"), W("ToolbarWindow32"), W("SysTabControl32"), W("tooltips_class32"), W("SysListView32"),
        W("SysHeader32"), W("ReBarWindow32"), W("ComboBoxEx32"), W("SysTreeView32"), W("msctls_progress32"),
        W("msctls_updown32"), W("RichEdit20W"), W("RichEdit20A") };
    enum { COUNT = sizeof(classes) / sizeof(*classes) };
    wndproc procs[COUNT];
    for (u32 i = 0; i < COUNT; ++i) {
        window_class info;
        if (!GetClassInfoW(0, classes[i], &info) || (u64)info.proc < 0x10000) return 2;
        procs[i] = info.proc;
        for (u32 j = 0; j < i; ++j) if (procs[j] == procs[i]) return 3;
    }
    window_class ansi;
    if (!GetClassInfoA(0, "Edit", &ansi) || (u64)ansi.proc < 0x10000) return 4;

    // Superclassed controls behave like the originals.
    handle w = superclass(W("Button"), W("SuperButton"), 3, 20); // BS_AUTOCHECKBOX
    if (!w || !seen) return 10;
    if (SendMessageW(w, 0xf0, 0, 0) != 0 || (SendMessageW(w, 0xf5, 0, 0), SendMessageW(w, 0xf0, 0, 0)) != 1 || clicks != 1) return 11;
    if (!DestroyWindow(w)) return 12;

    u16 text[64];
    char narrow[64];
    w = superclass(W("Edit"), W("SuperEdit"), 0, 20);
    if (!w || GetWindowTextW(w, text, 64) != 4 || !same(text, W("text"))) return 13;
    if (!SetWindowTextW(w, W("na\u00efve")) || GetWindowTextA(w, narrow, 64) != 6 || !same8(narrow, "na\xc3\xafve")) return 14;
    SendMessageW(w, 0xb1, 1, 3); // EM_SETSEL, EM_REPLACESEL
    SendMessageW(w, 0xc2, 0, (u64)W("--"));
    if (original(w, WM_GETTEXT, 64, (u64)text) != 5 || !same(text, W("n--ve"))) return 15;
    // The ANSI procedure takes ANSI text.
    if (!ansi.proc(w, WM_SETTEXT, 0, (u64)"\xc3\xa9t") || original(w, WM_GETTEXT, 64, (u64)text) != 2 || !same(text, W("\u00e9t"))) return 16;
    if (CallWindowProcW(original, w, WM_GETTEXT, 64, (u64)text) != 2 ||
        CallWindowProcA(ansi.proc, w, WM_GETTEXT, 64, (u64)narrow) != 3) return 17;
    if (!DestroyWindow(w)) return 18;

    w = superclass(W("ListBox"), W("SuperList"), 0, 60);
    if (!w || SendMessageW(w, 0x180, 0, (u64)W("one")) != 0 || SendMessageA(w, 0x180, 0, (u64)"two") != 1 ||
        SendMessageW(w, 0x18b, 0, 0) != 2 || SendMessageW(w, 0x189, 1, (u64)text) != 3 || !same(text, W("two"))) return 19;
    w = superclass(W("ComboBox"), W("SuperCombo"), 3, 200); // CBS_DROPDOWNLIST
    int box[4];
    if (!w || SendMessageW(w, 0x143, 0, (u64)W("item")) != 0 || SendMessageW(w, 0x146, 0, 0) != 1) return 20;
    if (!GetWindowRect(w, box) || box[3] - box[1] >= 100) return 21; // closed: only the field
    w = superclass(W("SysTabControl32"), W("SuperTabs"), 0, 60);
    if (!w || SendMessageW(w, 0x1304, 0, 0) != 0) return 22;
    w = superclass(W("SysListView32"), W("SuperView"), 1, 60);
    if (!w || SendMessageW(w, 0x1004, 0, 0) != 0) return 23;
    w = superclass(W("SysTreeView32"), W("SuperTree"), 0, 60);
    if (!w || SendMessageW(w, 0x1105, 0, 0) != 0) return 24;
    w = superclass(W("msctls_progress32"), W("SuperProgress"), 0, 20);
    if (!w || (SendMessageW(w, 0x402, 40, 0), SendMessageW(w, 0x408, 0, 0)) != 40) return 25;
    w = superclass(W("RichEdit20W"), W("SuperRich"), 4, 60);
    if (!w || !SetWindowTextW(w, W("rich")) || GetWindowTextW(w, text, 64) != 4 || !same(text, W("rich"))) return 26;
    w = superclass(W("Static"), W("SuperStatic"), 0, 20);
    if (!w || (SendMessageW(w, 0x30, 0, 0), SendMessageW(w, 0x31, 0, 0))) return 27; // WM_SETFONT, WM_GETFONT
    w = superclass(W("#32770"), W("SuperDialog"), 0, 60);
    if (!w || SendMessageW(w, 0x400, 0, 0) >> 16 == 0x534b) return 28; // DM_GETDEFID: none yet

    // Subclassing: the address GetWindowLongPtr returns can be called.
    w = CreateWindowExW(0, W("Edit"), W("old"), 0x50000000, 0, 0, 90, 20, top, 0, app, 0);
    subclassed = (wndproc)GetWindowLongPtrW(w, -4);
    if (!w || (u64)subclassed < 0x10000 || !GetWindowLongPtrA(w, -4)) return 30;
    if ((wndproc)SetWindowLongPtrW(w, -4, (u64)sub_proc) != subclassed) return 31;
    seen = 0;
    if (!SetWindowTextW(w, W("new")) || !seen || GetWindowTextW(w, text, 64) != 3 || !same(text, W("new"))) return 32;
    if ((wndproc)SetWindowLongPtrW(w, -4, (u64)subclassed) != sub_proc) return 33;
    seen = 0;
    if (GetWindowTextW(w, text, 64) != 3 || seen) return 34;
    SetLastError(0);
    if (subclassed((handle)0x1234, WM_USER, 0, 0) || GetLastError() != 1400) return 35;

    // Queries leave a painted tab control or toolbar painted.
    static const u16* const quiet[] = { W("SysTabControl32"), W("ToolbarWindow32") };
    static const u32 queries[] = { 0x1304, 0x130b, 0x418, 0x431 }; // item count, selection; button count, image list
    for (u32 i = 0; i < 2; ++i) {
        w = CreateWindowExW(0, quiet[i], 0, 0x50000000, 0, 0, 90, 20, top, 0, app, 0);
        if (!w || !UpdateWindow(w) || GetUpdateRect(w, 0, 0)) return 40;
        SendMessageW(w, queries[2 * i], 0, 0);
        SendMessageW(w, queries[2 * i + 1], 0, 0);
        if (GetUpdateRect(w, 0, 0)) return 41;
    }
    return DestroyWindow(top) ? 0 : 50;
}

int entry(void) {
    const int code = run();
    if (code) return code;
    return PRINT("superclass OK\n") ? 0 : 99;
}
