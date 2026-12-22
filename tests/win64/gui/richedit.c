// RichEdit controls from riched20.dll, riched32.dll and msftedit.dll:
// class registration on load, text and selection, character formats,
// search, notifications, undo, RTF and plain-text streams, the text limit,
// URL detection and painting through the window surface.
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
typedef struct { int first, last; } range;
typedef struct {
    u32 size, mask, effects;
    int height, offset;
    u32 color;
    u8 charset, pitch;
    u16 face[32];
    u16 weight;
    short spacing;
    u32 back, lcid, reserved;
    short style;
    u16 kerning;
    u8 underline, animation, author, underline_color;
} charformat;
typedef struct { range chrg; const u16* text; range found; } find_text;
#pragma pack(push, 4) // richedit.h packs its structures to 4 bytes
typedef struct { u64 cookie; u32 error; u32 (*callback)(u64, u8*, int, int*); } edit_stream;
#pragma pack(pop)
_Static_assert(sizeof(edit_stream) == 20, "EDITSTREAM is packed");
typedef struct { u32 flags, codepage; } text_length;
typedef struct { handle from; u64 id; u32 code; } notify_header;
typedef struct { notify_header header; range chrg; u16 type; } selection_change;

IMPORT u16 RegisterClassExW(const window_class*);
IMPORT handle CreateWindowExW(u32, const u16*, const u16*, u32, int, int, int, int, handle, handle, handle, handle);
IMPORT handle CreateWindowExA(u32, const char*, const char*, u32, int, int, int, int, handle, handle, handle, handle);
IMPORT int DestroyWindow(handle);
IMPORT u64 DefWindowProcW(handle, u32, u64, u64);
IMPORT u64 SendMessageW(handle, u32, u64, u64);
IMPORT u64 SendMessageA(handle, u32, u64, u64);
IMPORT handle SetFocus(handle);
IMPORT int UpdateWindow(handle);
IMPORT int InvalidateRect(handle, const void*, int);
IMPORT handle GetDC(handle);
IMPORT int ReleaseDC(handle, handle);
IMPORT u32 GetPixel(handle, int, int);
IMPORT int GetScrollInfo(handle, int, void*);

enum {
    SETTEXT = 0x0c, GETTEXT = 0x0d, GETTEXTLENGTH = 0x0e, COMMAND = 0x111, NOTIFY = 0x4e,
    EM_SETSEL = 0xb1, EM_GETLINECOUNT = 0xba, EM_REPLACESEL = 0xc2, EM_CANUNDO = 0xc6, EM_UNDO = 0xc7,
    EM_EXGETSEL = 0x434, EM_EXLIMITTEXT = 0x435, EM_GETCHARFORMAT = 0x43a, EM_GETSELTEXT = 0x43e,
    EM_SETBKGNDCOLOR = 0x443, EM_SETCHARFORMAT = 0x444, EM_SETEVENTMASK = 0x445, EM_STREAMIN = 0x449,
    EM_STREAMOUT = 0x44a, EM_REDO = 0x454, EM_CANREDO = 0x455, EM_AUTOURLDETECT = 0x45b,
    EM_GETTEXTLENGTHEX = 0x45f, EM_FINDTEXTEXW = 0x47c,
    CFM_BOLD = 1, CFM_LINK = 0x20, CFM_COLOR = 0x40000000, CFE_BOLD = 1, CFE_LINK = 0x20,
    SCF_SELECTION = 1, SCF_ALL = 4, SF_TEXT = 1, SF_RTF = 2, SF_UNICODE = 0x10,
    ENM_CHANGE = 1, ENM_SELCHANGE = 0x80000, ID = 5,
};

static window_class cls;
static u32 changes, selections, maxed, bad, default_asked;
static range last_selection;
static char out[4096];
static int out_length;
static const char* in;
static int in_length, in_offset;

static u64 frame_proc(handle window, u32 msg, u64 w, u64 l) {
    if (msg == 0x400) { ++default_asked; return 0; } // DM_GETDEFID
    if (msg == COMMAND && (u16)w == ID) {
        if ((u16)(w >> 16) == 0x300) ++changes;
        if ((u16)(w >> 16) == 0x501) ++maxed;
        return 0;
    }
    if (msg == NOTIFY) {
        const notify_header* header = (const notify_header*)l;
        if (header->id != ID) bad = 1;
        if (header->code == 0x702) {
            ++selections;
            last_selection = ((const selection_change*)l)->chrg;
        }
        return 0;
    }
    return DefWindowProcW(window, msg, w, l);
}

static u32 write_out(u64 cookie, u8* bytes, int count, int* done) {
    if (cookie != 77) return 1;
    for (int i = 0; i < count && out_length < (int)sizeof(out) - 1; ++i) out[out_length++] = (char)bytes[i];
    *done = count;
    return 0;
}

static u32 read_in(u64 cookie, u8* bytes, int count, int* done) {
    if (cookie != 78) return 1;
    int n = 0;
    // Deliver at most 7 bytes per call to exercise chunking.
    while (n < count && n < 7 && in_offset < in_length) bytes[n++] = (u8)in[in_offset++];
    *done = n;
    return 0;
}

static int contains(const char* text, int length, const char* needle) {
    for (int i = 0; i < length; ++i) {
        int k = 0;
        while (needle[k] && i + k < length && text[i + k] == needle[k]) ++k;
        if (!needle[k]) return 1;
    }
    return 0;
}

static int same(const u16* a, const u16* b) {
    while (*a && *a == *b) ++a, ++b;
    return *a == *b;
}

static int length(const char* s) { int n = 0; while (s[n]) ++n; return n; }

static charformat format(handle edit) {
    charformat f = {sizeof(f)};
    SendMessageW(edit, EM_GETCHARFORMAT, SCF_SELECTION, (u64)&f);
    return f;
}

int entry(void) {
    u16 text[128];
    if (CreateWindowExW(0, W("RichEdit20W"), W(""), 0x50000004, 0, 0, 10, 10, 0, 0, 0, 0)) return 1;
    if (!LoadLibraryW(W("riched20.dll"))) return 2;
    cls.size = sizeof(cls);
    cls.proc = frame_proc;
    cls.instance = GetModuleHandleW(0);
    cls.class_name = W("RichFrame");
    if (!RegisterClassExW(&cls)) return 3;
    handle frame = CreateWindowExW(0, cls.class_name, W("frame"), 0x10cf0000, 0, 0, 320, 240, 0, 0, cls.instance, 0);
    handle edit = CreateWindowExW(0, W("RichEdit20W"), W(""), 0x50000004, 0, 0, 200, 80, frame, (handle)ID,
                                  cls.instance, 0);
    if (!frame || !edit) return 4;

    // Text, selection and character formats.
    SendMessageW(edit, SETTEXT, 0, (u64)W("Hello world"));
    if (SendMessageW(edit, GETTEXTLENGTH, 0, 0) != 11) return 5;
    SendMessageW(edit, EM_SETSEL, 0, 5);
    charformat bold = {sizeof(bold), CFM_BOLD | CFM_COLOR, CFE_BOLD, 0, 0, 0x0000ff};
    if (SendMessageW(edit, EM_SETCHARFORMAT, SCF_SELECTION, (u64)&bold) != 1) return 6;
    charformat f = format(edit);
    if (!(f.mask & CFM_BOLD) || !(f.effects & CFE_BOLD) || !(f.mask & CFM_COLOR) || f.color != 0xff) return 7;
    SendMessageW(edit, EM_SETSEL, 3, 8);
    f = format(edit);
    if ((f.mask & CFM_BOLD) || (f.mask & CFM_COLOR)) return 8;
    range selected;
    SendMessageW(edit, EM_EXGETSEL, 0, (u64)&selected);
    if (selected.first != 3 || selected.last != 8) return 9;

    // Search.
    find_text search = {{0, -1}, W("WORLD"), {0, 0}};
    if (SendMessageW(edit, EM_FINDTEXTEXW, 1, (u64)&search) != 6 || search.found.first != 6 ||
        search.found.last != 11) return 10;
    if ((long long)SendMessageW(edit, EM_FINDTEXTEXW, 1 | 4, (u64)&search) != -1) return 11;
    search.chrg.first = 11;
    search.chrg.last = 0;
    search.text = W("o");
    if (SendMessageW(edit, EM_FINDTEXTEXW, 0, (u64)&search) != 7) return 12; // backward

    // Notifications and undo.
    SendMessageW(edit, EM_SETEVENTMASK, 0, ENM_CHANGE | ENM_SELCHANGE);
    SendMessageW(edit, EM_SETSEL, 11, 11);
    if (selections != 1 || last_selection.first != 11 || last_selection.last != 11) return 13;
    SendMessageW(edit, EM_REPLACESEL, 1, (u64)W("!"));
    SendMessageW(edit, GETTEXT, 128, (u64)text);
    if (!same(text, W("Hello world!")) || !changes) return 14;
    if (!SendMessageW(edit, EM_CANUNDO, 0, 0) || !SendMessageW(edit, EM_UNDO, 0, 0)) return 15;
    SendMessageW(edit, GETTEXT, 128, (u64)text);
    if (!same(text, W("Hello world")) || !SendMessageW(edit, EM_CANREDO, 0, 0)) return 16;
    SendMessageW(edit, EM_REDO, 0, 0);
    if (SendMessageW(edit, GETTEXTLENGTH, 0, 0) != 12) return 17;
    SendMessageW(edit, EM_SETEVENTMASK, 0, 0);

    // RTF out and in.
    edit_stream stream = {77, 0, write_out};
    if (SendMessageW(edit, EM_STREAMOUT, SF_RTF, (u64)&stream) != (u64)out_length || stream.error) return 18;
    if (!contains(out, out_length, "{\\rtf1") || !contains(out, out_length, "\\b") ||
        !contains(out, out_length, "Hello") || !contains(out, out_length, "world!")) return 19;
    in = "{\\rtf1\\ansi{\\fonttbl{\\f0 Arial;}}{\\colortbl;\\red0\\green128\\blue0;}\\f0 {\\b Bold} \\cf1 green\\par next \\u960?}";
    in_length = length(in);
    edit_stream source = {78, 0, read_in};
    if (SendMessageW(edit, EM_STREAMIN, SF_RTF, (u64)&source) != 17 || source.error) return 20;
    SendMessageW(edit, GETTEXT, 128, (u64)text);
    if (!same(text, W("Bold green\r\nnext \u03c0"))) return 21;
    if (SendMessageW(edit, EM_GETLINECOUNT, 0, 0) != 2) return 22;
    text_length plain = {0, 1200}, crlf = {1, 1200};
    if (SendMessageW(edit, EM_GETTEXTLENGTHEX, (u64)&plain, 0) != 17 ||
        SendMessageW(edit, EM_GETTEXTLENGTHEX, (u64)&crlf, 0) != 18) return 23;
    SendMessageW(edit, EM_SETSEL, 0, 4);
    if (!(format(edit).effects & CFE_BOLD)) return 24;
    SendMessageW(edit, EM_SETSEL, 5, 10);
    f = format(edit);
    if ((f.effects & CFE_BOLD) || f.color != 0x008000) return 25;

    // Plain Unicode text in. The result counts bytes.
    in = "p\0l\0a\0i\0n\0";
    in_length = 10;
    in_offset = 0;
    if (SendMessageW(edit, EM_STREAMIN, SF_TEXT | SF_UNICODE, (u64)&source) != 10) return 26;
    SendMessageW(edit, GETTEXT, 128, (u64)text);
    if (!same(text, W("plain"))) return 27;

    // The text limit truncates and reports EN_MAXTEXT.
    SendMessageW(edit, EM_EXLIMITTEXT, 0, 8);
    SendMessageW(edit, EM_SETSEL, 0, -1);
    SendMessageW(edit, EM_REPLACESEL, 0, (u64)W("0123456789abc"));
    if (SendMessageW(edit, GETTEXTLENGTH, 0, 0) != 8 || maxed != 1) return 28;
    SendMessageW(edit, EM_EXLIMITTEXT, 0, 1000);

    // URL detection marks links.
    SendMessageW(edit, EM_AUTOURLDETECT, 1, 0);
    SendMessageW(edit, SETTEXT, 0, (u64)W("see http://example.org now"));
    SendMessageW(edit, EM_SETSEL, 6, 12);
    f = format(edit);
    if (!(f.mask & CFM_LINK) || !(f.effects & CFE_LINK)) return 29;
    SendMessageW(edit, EM_SETSEL, 0, 3);
    if (format(edit).effects & CFE_LINK) return 30;
    SendMessageW(edit, EM_AUTOURLDETECT, 0, 0);

    // Painting: background colour, the selection highlight and coloured text.
    SendMessageW(edit, EM_SETBKGNDCOLOR, 0, 0x00ffff);
    SendMessageW(edit, SETTEXT, 0, (u64)W("Hello"));
    SetFocus(edit);
    SendMessageW(edit, EM_SETSEL, 0, -1);
    InvalidateRect(edit, 0, 1);
    UpdateWindow(edit);
    handle dc = GetDC(edit);
    if (GetPixel(dc, 190, 70) != 0x00ffff) return 31;
    int highlight = 0;
    for (int y = 0; y < 24 && !highlight; ++y)
        for (int x = 0; x < 60; ++x) if (GetPixel(dc, x, y) == 0xd77800) { highlight = 1; break; }
    if (!highlight) return 32;
    charformat red = {sizeof(red), CFM_COLOR, 0, 0, 0, 0x0000ff};
    SendMessageW(edit, EM_SETCHARFORMAT, SCF_ALL, (u64)&red);
    SendMessageW(edit, EM_SETSEL, 0, 0);
    InvalidateRect(edit, 0, 1);
    UpdateWindow(edit);
    int ink = 0;
    for (int y = 0; y < 24 && !ink; ++y)
        for (int x = 0; x < 60; ++x) {
            const u32 c = GetPixel(dc, x, y);
            if ((c & 0xff) > 0xa0 && ((c >> 8) & 0xff) < 0x60 && (c >> 16) < 0x60) { ink = 1; break; }
        }
    if (!ink) return 33;
    ReleaseDC(edit, dc);

    // RichEdit 1.0 keeps CR LF; RichEdit 2.0 stores CR and reports CR LF.
    SendMessageW(edit, SETTEXT, 0, (u64)W("a\r\nb"));
    plain.flags = 0;
    if (SendMessageW(edit, GETTEXTLENGTH, 0, 0) != 4 || SendMessageW(edit, EM_GETTEXTLENGTHEX, (u64)&plain, 0) != 3)
        return 34;
    if (CreateWindowExW(0, W("RichEdit"), W(""), 0x50000004, 0, 0, 10, 10, frame, 0, 0, 0)) return 35;
    if (!LoadLibraryW(W("riched32.dll"))) return 36;
    handle old = CreateWindowExW(0, W("RichEdit"), W(""), 0x50000004, 0, 100, 100, 50, frame, 0, 0, 0);
    if (!old) return 37;
    SendMessageW(old, SETTEXT, 0, (u64)W("a\r\nb"));
    if (SendMessageW(old, GETTEXTLENGTH, 0, 0) != 4 || SendMessageW(old, EM_GETLINECOUNT, 0, 0) != 2) return 38;

    if (!LoadLibraryW(W("msftedit.dll"))) return 39;
    handle modern = CreateWindowExW(0, W("RICHEDIT50W"), W("fifty"), 0x50000004, 100, 100, 100, 50, frame, 0, 0, 0);
    if (!modern || SendMessageW(modern, GETTEXTLENGTH, 0, 0) != 5) return 40;

    // The ANSI class returns narrow strings from EM_GETSELTEXT.
    handle narrow = CreateWindowExA(0, "RichEdit20A", "", 0x50000004, 0, 160, 100, 40, frame, 0, 0, 0);
    if (!narrow) return 41;
    SendMessageA(narrow, SETTEXT, 0, (u64)"abc");
    SendMessageA(narrow, EM_SETSEL, 0, -1);
    char bytes[16] = {0};
    if (SendMessageA(narrow, EM_GETSELTEXT, 0, (u64)bytes) != 3 || bytes[0] != 'a' || bytes[2] != 'c' || bytes[3])
        return 42;

    // A bar that went away keeps its range, and an owned popup in dialog mode
    // asks its owner for the default button.
    handle popup = CreateWindowExW(0, W("RichEdit20W"), W(""), 0x80200004, 0, 0, 100, 40, frame, 0, 0, 0);
    if (!popup) return 45;
    SendMessageW(popup, SETTEXT, 0, (u64)W("1\r2\r3\r4\r5\r6\r7\r8\r9\r10\r11\r12"));
    SendMessageW(popup, SETTEXT, 0, 0);
    struct { u32 size, mask; int low, high; u32 page; int position, track; } bar = {28, 3, 0, 0, 0, 0, 0};
    if (!GetScrollInfo(popup, 1, &bar) || bar.low || !bar.high || !bar.page) return 46;
    u64 message[6] = {0};
    SendMessageW(popup, 0x87, 0, (u64)message); // WM_GETDLGCODE from IsDialogMessage
    SendMessageW(popup, 0x100, 13, 0x1c0001);
    if (default_asked != 1 || !DestroyWindow(popup)) return 47;

    if (bad) return 43;
    DestroyWindow(frame);
    return PRINT("GUI RichEdit OK\n") ? 0 : 44;
}
