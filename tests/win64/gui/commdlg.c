// ChooseColor and ChooseFont as scripted modal dialogs, and FindText as a
// modeless dialog that reports each command to its owner.
#include "api.h"

typedef u64 (*wndproc)(handle, u32, u64, u64);
typedef struct {
    u32 style; wndproc proc; int class_extra, window_extra;
    handle instance, icon, cursor, background; const u16 *menu, *name;
} window_class;
typedef struct { handle window; u32 id; u64 w, l; u32 time; int x, y; u32 reserved; } message;
typedef struct { u32 size; handle owner, instance; u32 result; u32 *custom; u32 flags; u64 data; void *hook; const u16 *name; } choose_color;
typedef struct {
    int height, width, escapement, orientation, weight;
    u8 italic, underline, strike, charset, precision, clip, quality, pitch;
    u16 face[32];
} log_font;
typedef struct {
    u32 size; handle owner, dc; log_font *font; int points; u32 flags, color; u64 data; void *hook;
    const u16 *name; handle instance; u16 *style; u16 type, pad; int min, max;
} choose_font;
typedef struct {
    u32 size; handle owner, instance; u32 flags; u16 *find, *replace; u16 find_length, replace_length;
    u64 data; void *hook; const u16 *name;
} find_replace;

IMPORT u16 RegisterClassW(const window_class*);
IMPORT handle CreateWindowExW(u32, const u16*, const u16*, u32, int, int, int, int, handle, handle, handle, handle);
IMPORT u64 DefWindowProcW(handle, u32, u64, u64);
IMPORT int DestroyWindow(handle);
IMPORT int IsWindow(handle);
IMPORT int GetMessageW(message*, handle, u32, u32);
IMPORT int TranslateMessage(const message*);
IMPORT u64 DispatchMessageW(const message*);
IMPORT int IsDialogMessageW(handle, message*);
IMPORT void PostQuitMessage(int);
IMPORT u32 RegisterWindowMessageW(const u16*);
IMPORT int ChooseColorW(choose_color*);
IMPORT int ChooseFontW(choose_font*);
IMPORT handle FindTextW(find_replace*);
IMPORT handle ReplaceTextW(find_replace*);
IMPORT u32 CommDlgExtendedError(void);

static u32 find_message;
static u32 reports[4];
static int report_count;
static u16 seen[16];
static u64 __stdcall proc(handle w, u32 m, u64 wp, u64 lp) {
    if (m == find_message && find_message) {
        find_replace *fr = (find_replace*)lp;
        if (report_count < 4) reports[report_count++] = fr->flags;
        for (int i = 0; i < 15 && fr->find[i]; ++i) seen[i] = fr->find[i];
        if (fr->flags & 0x40) PostQuitMessage(0); // FR_DIALOGTERM
        return 0;
    }
    return DefWindowProcW(w, m, wp, lp);
}

static int same(const u16 *a, const char *b) {
    while (*a && *a == (u16)*b) { ++a; ++b; }
    return *a == (u16)*b;
}

static const u16 class_name[] = {'D', 'l', 'g', 'H', 'o', 's', 't', 0};
static const u16 find_name[] = {'c', 'o', 'm', 'm', 'd', 'l', 'g', '_', 'F', 'i', 'n', 'd', 'R', 'e', 'p', 'l', 'a', 'c', 'e', 0};

int entry(void) {
    window_class cls = {0, proc, 0, 0, 0, 0, 0, 0, 0, class_name};
    if (!RegisterClassW(&cls)) return 1;
    handle main = CreateWindowExW(0, class_name, class_name, 0x10cf0000, 0, 0, 400, 300, 0, 0, 0, 0);
    if (!main) return 2;

    // ChooseColor: "10,20,30" then OK; a second dialog is cancelled.
    u32 custom[16] = {0};
    choose_color cc = {sizeof(cc), main, 0, 0x00ff00, custom, 1, 0, 0, 0};
    if (!ChooseColorW(&cc) || cc.result != 0x1e140a) return 3;
    if (ChooseColorW(&cc) || CommDlgExtendedError() || cc.result != 0x1e140a) return 4;
    cc.size = 12;
    if (ChooseColorW(&cc) || CommDlgExtendedError() != 1) return 5; // CDERR_STRUCTSIZE

    // ChooseFont: "Courier New, 12, bold" then OK.
    log_font lf = {0};
    u16 style[32] = {0};
    choose_font cf = {sizeof(cf), main, 0, &lf, 0, 0x81, 0, 0, 0, 0, 0, style, 0, 0, 0, 0};
    if (!ChooseFontW(&cf)) return 6;
    if (lf.height != -16 || lf.weight != 700 || lf.italic || !same(lf.face, "Courier New") || cf.points != 120 ||
        !(cf.type & 0x100) || !same(style, "Bold")) return 7;

    // FindText: Find Next reports the current text, Cancel ends the dialog.
    find_message = RegisterWindowMessageW(find_name);
    static u16 what[32] = {'n', 'e', 'e', 'd', 'l', 'e', 0};
    find_replace fr = {sizeof(fr), main, 0, 1 | 4, what, 0, 32, 0, 0, 0, 0};
    fr.find_length = 0;
    if (FindTextW(&fr) || CommDlgExtendedError() != 0x4001) return 8; // FRERR_BUFFERLENGTHZERO
    fr.find_length = 32;
    handle dialog = FindTextW(&fr);
    if (!dialog || !IsWindow(dialog)) return 9;
    message msg;
    while (GetMessageW(&msg, 0, 0, 0) > 0) {
        if (IsDialogMessageW(dialog, &msg)) continue;
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    if (report_count != 2 || !(reports[0] & 8) || !(reports[0] & 1) || !(reports[0] & 4) || !(reports[1] & 0x40)) return 10;
    if (!same(seen, "needle") || IsWindow(dialog)) return 11;
    find_replace bad = fr;
    bad.replace = 0;
    if (ReplaceTextW(&bad) || CommDlgExtendedError() != 0x4001) return 12;
    if (!DestroyWindow(main)) return 13;
    return PRINT("GUI common dialogs OK\n") ? 0 : 14;
}
