// The track bar, SysLink, hot key, IP address, pager, month calendar, date
// picker and animation classes: their messages, keyboard and mouse input and
// what they tell their parent.
#include "api.h"

typedef u64 (*wndproc)(handle,u32,u64,u64);
typedef struct {
    u32 style; wndproc proc; int class_extra, window_extra;
    handle instance, icon, cursor, background; const void *menu_name, *class_name;
} window_class;
typedef struct { handle window; u64 id; int code; u32 pad; } header;
typedef struct { u16 year, month, weekday, day, hour, minute, second, ms; } date;
typedef struct { u32 mask; int index; u32 state, state_mask; u16 id[48], url[2084]; } link_item;
typedef struct { header h; link_item item; } link_note;
typedef struct { header h; u32 flags; date time; } date_note;
typedef struct { header h; int field, value; } address_note;
typedef struct { int left, top, right, bottom; } rect;
typedef struct { header h; u32 flag; rect parent; int width, height; } size_note;
typedef struct { int x, y; } size;

IMPORT int InitCommonControlsEx(const void*);
IMPORT u16 RegisterClassW(const window_class*);
IMPORT handle CreateWindowExW(u32,const u16*,const u16*,u32,int,int,int,int,handle,handle,handle,handle);
IMPORT int DestroyWindow(handle);
IMPORT u64 DefWindowProcW(handle,u32,u64,u64);
IMPORT u64 SendMessageW(handle,u32,u64,u64);
IMPORT u64 SetWindowLongPtrW(handle,int,u64);
IMPORT u64 GetWindowLongPtrW(handle,int);
IMPORT int GetWindowTextW(handle,u16*,int);
IMPORT handle SetFocus(handle);
IMPORT handle GetFocus(void);
IMPORT int IsWindow(handle);
IMPORT int UpdateWindow(handle);

#define CHILD 0x50000000u
#define AT(x,y) ((u64)(u32)(((y) << 16) | ((x) & 0xffff)))

static handle app, top;
static int scrolls, scroll_code, colored, clicks, last_code, changes, field_index, field_value, sized;
static u32 command_code;
static u16 clicked_id[48];
static date picked;

static u64 parent(handle window, u32 id, u64 wp, u64 lp) {
    if (id == 0x114) { ++scrolls; scroll_code = (int)(wp & 0xffff); return 0; }
    if (id == 0x138) ++colored; // WM_CTLCOLORSTATIC
    if (id == 0x111) command_code = (u32)wp >> 16;
    if (id == 0x4e) {
        const header *h = (const header*)lp;
        last_code = h->code;
        if (h->code == -2 || h->code == -4) { // NM_CLICK, NM_RETURN
            ++clicks;
            if (h->id == 2) for (int i = 0; i < 48; ++i) clicked_id[i] = ((const link_note*)lp)->item.id[i];
        }
        if (h->code == -759) { ++changes; picked = ((const date_note*)lp)->time; } // DTN_DATETIMECHANGE
        if (h->code == -860) { // IPN_FIELDCHANGED
            field_index = ((const address_note*)lp)->field;
            field_value = ((const address_note*)lp)->value;
        }
        if (h->code == -902) { ++sized; ((size_note*)lp)->width = 300; } // PGN_CALCSIZE
    }
    return DefWindowProcW(window, id, wp, lp);
}

static u32 styles[2];
static int style_messages;
static wndproc original;
static u64 filter(handle window, u32 id, u64 wp, u64 lp) {
    if (id == 0x7c || id == 0x7d) {
        ++style_messages;
        styles[0] = ((const u32*)lp)[0];
        styles[1] = ((const u32*)lp)[1];
        if (id == 0x7c) ((u32*)lp)[1] |= 0x10000; // add WS_TABSTOP
    }
    return original(window, id, wp, lp);
}

static handle make(const u16 *klass, const u16 *title, u32 style, int w, int h, u64 id) {
    return CreateWindowExW(0, klass, title, CHILD | style, 5, 5, w, h, top, (handle)id, app, 0);
}
static int same(const u16 *a, const u16 *b) {
    while (*a && *a == *b) { ++a; ++b; }
    return *a == *b;
}

static int trackbar(void) {
    const handle bar = make(W("msctls_trackbar32"), 0, 1, 200, 30, 1);
    if (!bar) return 10;
    if (SendMessageW(bar, 0x402, 0, 0) != 100 || SendMessageW(bar, 0x400, 0, 0)) return 11;
    SendMessageW(bar, 0x406, 1, 10 | 50 << 16); // TBM_SETRANGE
    if (SendMessageW(bar, 0x401, 0, 0) != 10 || SendMessageW(bar, 0x402, 0, 0) != 50) return 12;
    if (SendMessageW(bar, 0x400, 0, 0) != 10) return 13;
    SendMessageW(bar, 0x405, 1, 99);
    if (SendMessageW(bar, 0x400, 0, 0) != 50 || scrolls) return 14; // no notification for TBM_SETPOS
    SendMessageW(bar, 0x405, 1, 20);
    UpdateWindow(bar);
    if (!colored) return 15;
    SendMessageW(bar, 0x100, 0x27, 0); // right
    if (SendMessageW(bar, 0x400, 0, 0) != 21 || scrolls != 1 || scroll_code != 1) return 16;
    SendMessageW(bar, 0x101, 0x27, 0);
    if (scrolls != 2 || scroll_code != 8) return 17; // TB_ENDTRACK
    SendMessageW(bar, 0x100, 0x23, 0); // end
    if (SendMessageW(bar, 0x400, 0, 0) != 50 || scroll_code != 7) return 18;
    original = (wndproc)SetWindowLongPtrW(bar, -4, (u64)filter);
    const u32 before = (u32)GetWindowLongPtrW(bar, -16);
    SetWindowLongPtrW(bar, -16, before | 0x10);
    if (style_messages != 2 || styles[0] != before || styles[1] != (before | 0x10010)) return 19;
    if ((u32)GetWindowLongPtrW(bar, -16) != (before | 0x10010)) return 20;
    return DestroyWindow(bar) ? 0 : 21;
}

static int syslink(void) {
    static link_item item;
    const handle link = make(W("SysLink"), W("<a href=\"first\" id=\"one\">Open</a> or <a id=\"two\">close</a>"), 0x10000, 200, 30, 2);
    if (!link) return 30;
    item.mask = 1 | 4 | 8; // LIF_ITEMINDEX | LIF_ITEMID | LIF_URL
    item.index = 0;
    if (!SendMessageW(link, 0x703, 0, (u64)&item) || !same(item.id, W("one")) || !same(item.url, W("first"))) return 31;
    item.index = 1;
    if (!SendMessageW(link, 0x703, 0, (u64)&item) || !same(item.id, W("two")) || item.url[0]) return 32;
    item.index = 2;
    if (SendMessageW(link, 0x703, 0, (u64)&item)) return 33;
    SendMessageW(link, 0x201, 1, AT(4, 6));
    SendMessageW(link, 0x202, 0, AT(4, 6));
    if (clicks != 1 || !same(clicked_id, W("one"))) return 34;
    SendMessageW(link, 0x201, 1, AT(190, 28)); // beside the text
    SendMessageW(link, 0x202, 0, AT(190, 28));
    if (clicks != 1) return 35;
    return DestroyWindow(link) ? 0 : 36;
}

static int hot_key(void) {
    const handle key = make(W("msctls_hotkey32"), 0, 0, 100, 20, 3);
    if (!key) return 40;
    if (SendMessageW(key, 0x402, 0, 0)) return 41;
    SendMessageW(key, 0x401, 'K' | 2 << 8, 0); // Ctrl+K
    if (SendMessageW(key, 0x402, 0, 0) != ('K' | 2 << 8)) return 42;
    command_code = 0;
    SendMessageW(key, 0x100, 'M', 0);
    if ((SendMessageW(key, 0x402, 0, 0) & 0xff) != 'M' || command_code != 0x300) return 43;
    return DestroyWindow(key) ? 0 : 44;
}

static int address(void) {
    u32 value = 0;
    const handle ip = make(W("SysIPAddress32"), 0, 0, 160, 22, 4);
    u16 text[32];
    if (!ip) return 50;
    if (!SendMessageW(ip, 0x469, 0, 0)) return 51; // IPM_ISBLANK
    SendMessageW(ip, 0x465, 0, 0xc0a80017);
    if (SendMessageW(ip, 0x466, 0, (u64)&value) != 4 || value != 0xc0a80017) return 52;
    if (GetWindowTextW(ip, text, 32) != 12 || !same(text, W("192.168.0.23"))) return 53;
    SendMessageW(ip, 0x468, 2, 0); // IPM_SETFOCUS
    const handle field = GetFocus();
    if (!field || field == ip || field == top) return 54;
    SendMessageW(field, 0xb1, 0, (u64)-1);
    SendMessageW(field, 0x102, '7', 0);
    if (SendMessageW(ip, 0x466, 0, (u64)&value) != 4 || value != 0xc0a80717) return 55;
    SendMessageW(ip, 0x468, 3, 0); // leaving a field reports it
    if (field_index != 2 || field_value != 7) return 56;
    SendMessageW(ip, 0x464, 0, 0);
    if (!SendMessageW(ip, 0x469, 0, 0)) return 57;
    return DestroyWindow(ip) && !IsWindow(field) ? 0 : 58;
}

static int pager(void) {
    const handle page = make(W("SysPager"), 0, 1, 100, 30, 5); // PGS_HORZ
    if (!page) return 60;
    const handle inside = CreateWindowExW(0, W("Static"), 0, CHILD, 0, 0, 300, 30, page, 0, app, 0);
    SendMessageW(page, 0x1401, 0, (u64)inside); // PGM_SETCHILD
    if (!sized) return 61;
    SendMessageW(page, 0x1408, 0, 40); // PGM_SETPOS
    if (SendMessageW(page, 0x1409, 0, 0) != 40) return 62;
    SendMessageW(page, 0x1408, 0, 5000);
    const u64 end = SendMessageW(page, 0x1409, 0, 0);
    if (end < 200 || end > 260) return 63; // the last part of the 300 pixels
    if (SendMessageW(page, 0x140c, 0, 1) == 1 || SendMessageW(page, 0x140c, 0, 0) != 1) return 64; // nothing follows
    return DestroyWindow(page) && !IsWindow(inside) ? 0 : 65;
}

static int calendar(void) {
    date day = {2024, 2, 0, 29, 0, 0, 0, 0}, range[2];
    rect box;
    const handle month = make(W("SysMonthCal32"), 0, 0, 250, 200, 6);
    if (!month) return 70;
    if (!SendMessageW(month, 0x1002, 0, (u64)&day)) return 71; // MCM_SETCURSEL
    day.day = 0;
    if (!SendMessageW(month, 0x1001, 0, (u64)&day)) return 72;
    if (day.year != 2024 || day.month != 2 || day.day != 29 || day.weekday != 4) return 73;
    if (SendMessageW(month, 0x1007, 0, (u64)range) < 1 || range[0].day != 1 || range[0].month != 2) return 74;
    if (!SendMessageW(month, 0x1009, 0, (u64)&box) || box.right < 100 || box.bottom < 80) return 75;
    SendMessageW(month, 0x100, 0x27, 0); // right
    SendMessageW(month, 0x1001, 0, (u64)&day);
    if (day.month != 3 || day.day != 1 || day.weekday != 5) return 76;
    day.month = 13;
    if (SendMessageW(month, 0x1002, 0, (u64)&day)) return 77;
    return DestroyWindow(month) ? 0 : 78;
}

static int picker(void) {
    date day = {2023, 12, 0, 31, 0, 0, 0, 0};
    u16 text[32];
    const handle pick = make(W("SysDateTimePick32"), 0, 0, 150, 24, 7);
    if (!pick) return 80;
    if (!SendMessageW(pick, 0x1002, 0, (u64)&day)) return 81; // DTM_SETSYSTEMTIME
    if (!SendMessageW(pick, 0x1050, 0, (u64)W("yyyy'-'MM'-'dd"))) return 82;
    if (GetWindowTextW(pick, text, 32) != 10 || !same(text, W("2023-12-31"))) return 83;
    if (changes) return 84;
    SetFocus(pick);
    SendMessageW(pick, 0x100, 0x26, 0); // up: next year
    if (changes != 1 || picked.year != 2024 || picked.month != 12) return 85;
    if (SendMessageW(pick, 0x1002, 1, 0)) return 86; // GDT_NONE needs DTS_SHOWNONE
    return DestroyWindow(pick) ? 0 : 87;
}

static int run(void) {
    static const u32 all[] = {8, 0xffff};
    app = GetModuleHandleW(0);
    const window_class k = {0, parent, 0, 0, app, 0, 0, 0, 0, W("CommonParent")};
    if (!InitCommonControlsEx(all) || !RegisterClassW(&k)) return 1;
    top = CreateWindowExW(0, k.class_name, 0, 0x10cf0000, 0, 0, 400, 300, 0, 0, app, 0);
    if (!top) return 2;
    int code;
    if ((code = trackbar()) || (code = syslink()) || (code = hot_key()) || (code = address()) ||
        (code = pager()) || (code = calendar()) || (code = picker())) return code;
    const handle film = make(W("SysAnimate32"), 0, 0, 50, 50, 8);
    if (!film || SendMessageW(film, 0x467, 0, (u64)W("no such file.avi"))) return 90; // ACM_OPENW
    if (SendMessageW(film, 0x465, (u64)-1, (u64)0xffff0000)) return 91; // ACM_PLAY without a clip
    return DestroyWindow(top) && !IsWindow(film) ? 0 : 92;
}

int entry(void) {
    const int code = run();
    if (code) return code;
    return PRINT("common classes OK\n") ? 0 : 99;
}
