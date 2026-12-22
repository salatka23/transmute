// Combo boxes with a real drop-down list: mouse and keyboard, the order of
// notifications, owner drawing and the size of the window and its list.
#include "api.h"

typedef u64 (*wndproc)(handle,u32,u64,u64);
typedef struct {
    u32 style; wndproc proc; int class_extra, window_extra;
    handle instance, icon, cursor, background; const void *menu_name, *class_name;
} window_class;
typedef struct { int left, top, right, bottom; } rect;
typedef struct { u32 size; rect item, button; u32 state; handle combo, edit, list; } combo_info;
typedef struct { u32 type, id, item, width, height; u64 data; } measure;
typedef struct { u32 type, id, item, action, state; handle window, dc; rect area; u64 data; } draw;

IMPORT u16 RegisterClassW(const window_class*);
IMPORT handle CreateWindowExW(u32,const u16*,const u16*,u32,int,int,int,int,handle,handle,handle,handle);
IMPORT int DestroyWindow(handle);
IMPORT u64 DefWindowProcW(handle,u32,u64,u64);
IMPORT u64 SendMessageW(handle,u32,u64,u64);
IMPORT u64 SendMessageA(handle,u32,u64,u64);
IMPORT int GetComboBoxInfo(handle,combo_info*);
IMPORT int GetWindowRect(handle,rect*);
IMPORT int GetClientRect(handle,rect*);
IMPORT int IsWindow(handle);
IMPORT int IsWindowVisible(handle);
IMPORT handle GetCapture(void);
IMPORT handle SetFocus(handle);
IMPORT handle GetFocus(void);
IMPORT int UpdateWindow(handle);
IMPORT handle GetParent(handle);
IMPORT int SetWindowPos(handle,handle,int,int,int,int,u32);

#define S(id,w,l) SendMessageW(box,id,(u64)(w),(u64)(l))
#define AT(x,y) ((u64)(((u32)(y) << 16) | ((u32)(x) & 0xffff)))

static handle app, top, box;
static u8 log[64];
static u32 count, measured, field_drawn, items_drawn, bad, deleted;

static u64 parent(handle window, u32 id, u64 wp, u64 lp) {
    if (id == 0x111 && (handle)lp == box && count < 64) log[count++] = (u8)(wp >> 16);
    if (id == 0x2c) {
        measure *m = (measure*)lp;
        ++measured;
        if (m->type != 3 || m->id != 21 || wp != 21) ++bad;
        m->height = m->item == (u32)-1 ? 30 : 25;
        return 1;
    }
    if (id == 0x2b) {
        const draw *d = (const draw*)lp;
        if (d->type != 3 || d->id != 21 || d->window != box || !d->dc) ++bad;
        if (d->state & 0x1000) { ++field_drawn; if (d->area.bottom - d->area.top != 30) ++bad; }
        else { ++items_drawn; if (d->area.bottom - d->area.top != 25 || d->data != 0x100 + d->item) ++bad; }
        return 1;
    }
    if (id == 0x2d) ++deleted;
    return DefWindowProcW(window, id, wp, lp);
}

static int logged(const char *codes) {
    u32 i = 0;
    for (; codes[i]; ++i) if (i >= count || log[i] != codes[i] - 'a') return 0;
    const int same = i == count;
    count = 0;
    return same;
}
static int text_is(const u16 *expected) {
    u16 text[32];
    S(0x0d, 32, text);
    u32 i = 0;
    while (expected[i] && expected[i] == text[i]) ++i;
    return expected[i] == text[i];
}

static int list_of_strings(void) {
    static const u16 *names[] = {W("one"), W("two"), W("three"), W("four")};
    combo_info info = {sizeof info};
    rect window, list;
    // CBS_DROPDOWNLIST | CBS_HASSTRINGS
    box = CreateWindowExW(0, W("ComboBox"), 0, 0x50200203, 10, 10, 120, 200, top, (handle)20, app, 0);
    if (!box || !GetComboBoxInfo(box, &info) || !info.list || info.edit != box || IsWindowVisible(info.list)) return 10;
    if (GetParent(info.list) == top || GetParent(info.list) == box) return 11;
    for (int i = 0; i < 4; ++i) if (S(0x143, 0, names[i]) != (u64)i) return 12;
    if (SendMessageA(box, 0x143, 0, (u64)"five") != 4 || S(0x158, -1, W("FIVE")) != 4) return 13;
    if (S(0x14e, 1, 0) != 1 || !text_is(W("two")) || count) return 14;
    // The window is as high as its selection field; the list keeps the rest.
    GetWindowRect(box, &window);
    if (window.bottom - window.top > 40 || !S(0x152, 0, &list) || list.bottom - list.top != 200) return 15;
    SetWindowPos(box, 0, 0, 0, 140, 160, 0x16);
    GetWindowRect(box, &window);
    if (window.bottom - window.top > 40 || !S(0x152, 0, &list) || list.bottom - list.top != 160) return 16;

    // Press the arrow, move over the list and release there.
    GetComboBoxInfo(box, &info);
    const u64 arrow = AT((info.button.left + info.button.right) / 2, (info.button.top + info.button.bottom) / 2);
    S(0x201, 1, arrow);
    if (GetFocus() != box || !S(0x157, 0, 0) || !IsWindowVisible(info.list) || GetCapture() != info.list) return 20;
    if (!logged("dh")) return 21; // CBN_SETFOCUS, CBN_DROPDOWN
    GetWindowRect(info.list, &list);
    const int row = (int)SendMessageW(info.list, 0x1a1, 0, 0);
    if (list.top != window.bottom || list.left != window.left || list.right - list.left != 140) return 22;
    if (list.bottom - list.top < 5 * row || list.bottom - list.top > 5 * row + 4) return 23;
    SendMessageW(info.list, 0x202, 0, AT(20, -10)); // the button comes up over the arrow
    if (!S(0x157, 0, 0)) return 24;
    SendMessageW(info.list, 0x200, 0, AT(20, 3 * row + 5));
    if (S(0x147, 0, 0) != 3 || count) return 25;
    SendMessageW(info.list, 0x201, 1, AT(20, 2 * row + 5));
    SendMessageW(info.list, 0x202, 0, AT(20, 2 * row + 5));
    if (S(0x157, 0, 0) || IsWindowVisible(info.list) || GetCapture() || S(0x147, 0, 0) != 2 || !text_is(W("three"))) return 26;
    if (!logged("jib")) return 27; // CBN_SELENDOK, CBN_CLOSEUP, CBN_SELCHANGE

    // The keyboard: Escape restores the selection, Enter accepts it.
    S(0x100, 0x73, 0); // F4
    S(0x100, 0x26, 0); // up
    if (!S(0x157, 0, 0) || S(0x147, 0, 0) != 1) return 30;
    S(0x100, 0x1b, 0);
    if (S(0x157, 0, 0) || S(0x147, 0, 0) != 2 || !logged("hbki")) return 31;
    S(0x100, 0x28, 0);
    if (S(0x147, 0, 0) != 3 || !logged("jb")) return 32;
    S(0x102, 'o', 0);
    if (S(0x147, 0, 0) || !text_is(W("one"))) return 33;
    count = 0;
    // Another window takes the focus.
    S(0x14f, 1, 0);
    SetFocus(top);
    if (S(0x157, 0, 0) || !logged("hkie")) return 34;
    if (S(0x144, 0, 0) != 4 || (int)S(0x147, 0, 0) != -1 || !text_is(W(""))) return 35;
    return DestroyWindow(box) && !IsWindow(info.list) ? 0 : 36;
}

static int owner_drawn(void) {
    combo_info info = {sizeof info};
    rect area;
    box = CreateWindowExW(0, W("ComboBox"), 0, 0x50000013, 10, 10, 120, 200, top, (handle)21, app, 0);
    if (!box || measured != 2 || bad) return 40;
    GetClientRect(box, &area);
    if (area.bottom != 36 || S(0x154, -1, 0) != 30 || S(0x154, 0, 0) != 25) return 41;
    for (int i = 0; i < 3; ++i) if (S(0x143, 0, 0x100 + i) != (u64)i || S(0x150, i, 0) != 0x100 + (u64)i) return 42;
    S(0x14e, 1, 0);
    if (!field_drawn || bad || items_drawn) return 43;
    GetComboBoxInfo(box, &info);
    S(0x14f, 1, 0);
    UpdateWindow(info.list);
    if (items_drawn != 3 || bad) return 44;
    if (!DestroyWindow(box) || IsWindow(info.list) || deleted != 3) return 45;
    return 0;
}

static int editable(void) {
    combo_info info = {sizeof info};
    box = CreateWindowExW(0, W("ComboBox"), 0, 0x50000142, 10, 10, 120, 200, top, (handle)22, app, 0); // CBS_DROPDOWN | CBS_SORT
    if (!box || !GetComboBoxInfo(box, &info) || !info.edit || info.edit == box) return 50;
    S(0x143, 0, W("beta"));
    S(0x143, 0, W("alpha"));
    count = 0;
    SetFocus(box);
    if (GetFocus() != info.edit || !logged("d")) return 51;
    SendMessageW(info.edit, 0x102, 'b', 0);
    if (!text_is(W("b")) || !logged("gf")) return 52; // CBN_EDITUPDATE, CBN_EDITCHANGE
    SendMessageW(info.edit, 0x100, 0x73, 0); // F4 selects what was typed
    if (S(0x147, 0, 0) != 1 || !logged("h")) return 53;
    SendMessageW(info.edit, 0x100, 0x26, 0);
    SendMessageW(info.edit, 0x100, 13, 0);
    if (S(0x147, 0, 0) || !text_is(W("alpha")) || S(0x157, 0, 0)) return 54;
    if (S(0x140, 0, 0) != (5 << 16)) return 55; // all of the text is selected
    S(0x14b, 0, 0);
    if (S(0x146, 0, 0) || !text_is(W(""))) return 56;
    return DestroyWindow(box) && !IsWindow(info.list) && !IsWindow(info.edit) ? 0 : 57;
}

int entry(void) {
    app = GetModuleHandleW(0);
    const window_class k = {0, parent, 0, 0, app, 0, 0, 0, 0, W("DropParent")};
    if (!RegisterClassW(&k)) return 1;
    top = CreateWindowExW(0, k.class_name, 0, 0x10cf0000, 0, 0, 400, 300, 0, 0, app, 0);
    if (!top) return 2;
    int code;
    if ((code = list_of_strings()) || (code = owner_drawn()) || (code = editable())) return code;
    return PRINT("drop-down lists OK\n") ? 0 : 99;
}
