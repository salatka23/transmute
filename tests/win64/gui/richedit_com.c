// The COM side of RichEdit: IRichEditOle and its embedded objects, the Text
// Object Model reached from it, and a windowless control from
// CreateTextServices driven through a guest ITextHost.
#include "api.h"

typedef struct { u32 a; u16 b, c; u8 d[8]; } guid;
typedef u32 (*query)(void*, const guid*, void**);
typedef u32 (*count)(void*);
typedef u32 (*get)(void*, void*);
typedef u32 (*put)(void*, long long);
typedef struct { void** v; } object;
#define CALL(p, slot, type) ((type)((object*)(p))->v[slot])
#define RELEASE(p) CALL(p, 2, count)(p)
typedef struct { int first, last; } range;
typedef struct { int left, top, right, bottom; } rect;
typedef struct {
    u32 size;
    int cp;
    guid clsid;
    void *ole, *storage, *site;
    int cx, cy;
    u32 aspect, flags, user;
} reobject;
_Static_assert(sizeof(reobject) == 72, "REOBJECT");

IMPORT handle CreateWindowExW(u32, const u16*, const u16*, u32, int, int, int, int, handle, handle, handle, handle);
IMPORT int DestroyWindow(handle);
IMPORT u64 SendMessageW(handle, u32, u64, u64);
IMPORT handle GetDC(handle);
IMPORT int ReleaseDC(handle, handle);
IMPORT u32 GetPixel(handle, int, int);
IMPORT handle CreateCompatibleDC(handle);
IMPORT handle CreateCompatibleBitmap(handle, int, int);
IMPORT handle SelectObject(handle, handle);
IMPORT int DeleteObject(handle);
IMPORT int DeleteDC(handle);
IMPORT int PatBlt(handle, int, int, int, int, u32);

static const guid iunknown = {0, 0, 0, {0xc0, 0, 0, 0, 0, 0, 0, 0x46}};
static const guid idispatch = {0x20400, 0, 0, {0xc0, 0, 0, 0, 0, 0, 0, 0x46}};
static const guid richole = {0x20d00, 0, 0, {0xc0, 0, 0, 0, 0, 0, 0, 0x46}};
static const guid document = {0x8cc497c0, 0xa1df, 0x11ce, {0x80, 0x98, 0, 0xaa, 0, 0x47, 0xbe, 0x5d}};
static const guid text_range = {0x8cc497c2, 0xa1df, 0x11ce, {0x80, 0x98, 0, 0xaa, 0, 0x47, 0xbe, 0x5d}};
static const guid nothing = {0x12345678, 1, 2, {3, 4, 5, 6, 7, 8, 9, 10}};

enum { SETTEXT = 0x0c, GETTEXT = 0x0d, CHAR = 0x102, SETSEL = 0xb1, UNDO = 0xc7, GETOLE = 0x43c, TRUE_ = -1, FALSE_ = 0 };

typedef u16* (*bstr_alloc)(const u16*);
typedef void (*bstr_free)(u16*);
static bstr_alloc alloc;
static bstr_free release;

static int same(const u16* a, const u16* b) {
    if (!a) return 0;
    while (*a && *a == *b) ++a, ++b;
    return *a == *b;
}
static int text_is(void* range_object, const u16* expected) {
    u16* text = 0;
    if (CALL(range_object, 7, get)(range_object, &text)) return 0;
    const int ok = same(text, expected);
    release(text);
    return ok;
}
static int number(void* target, int slot) {
    int value = -777;
    return CALL(target, slot, get)(target, &value) ? -778 : value;
}

// The text host: only what a windowless control needs. Every other method
// says that it is not implemented.
static u32 refs = 1, invalidated, notified, unexpected;
static rect client = {0, 0, 200, 60};
static u8 char_format[116], para_format[188];
static u32 host_query(void* self, const guid* id, void** out) {
    (void)id;
    *out = self;
    ++refs;
    return 0;
}
static u32 host_add(void* self) { (void)self; return ++refs; }
static u32 host_release(void* self) { (void)self; return --refs; }
static handle host_dc(void* self) { (void)self; return GetDC(0); }
static int host_release_dc(void* self, handle dc) { (void)self; return ReleaseDC(0, dc); }
static int yes(void* self) { (void)self; return 1; }
static u32 ok(void* self) { (void)self; return 0; }
static u32 missing(void* self) { (void)self; return 0x80004001; }
static void nothing_to_do(void* self) { (void)self; }
static void host_invalidate(void* self, const rect* area, int erase) { (void)self; (void)area; (void)erase; ++invalidated; }
static u32 host_client(void* self, rect* out) { (void)self; *out = client; return 0; }
static u32 host_inset(void* self, rect* out) { (void)self; *out = (rect){0, 0, 0, 0}; return 0; }
static u32 host_char(void* self, const void** out) { (void)self; *out = char_format; return 0; }
static u32 host_para(void* self, const void** out) { (void)self; *out = para_format; return 0; }
static u32 host_color(void* self, int index) { (void)self; return index == 5 ? 0xffffff : 0; }
static u32 host_word(void* self, u32* out) { (void)self; *out = 0; return 0; }
static u32 host_length(void* self, u32* out) { (void)self; *out = ~0u; return 0; }
static u32 host_password(void* self, u16* out) { (void)self; *out = '*'; return 1; }
static u32 host_accelerator(void* self, int* out) { (void)self; *out = -1; return 0; }
static u32 host_extent(void* self, int* out) { (void)self; out[0] = 5000; out[1] = 1500; return 0; }
static u32 host_bits(void* self, u32 mask, u32* out) { (void)self; *out = mask & 3; return 0; } // rich text, multiline
static u32 host_notify(void* self, u32 code, void* data) {
    (void)self;
    (void)data;
    if (code == 0x300) ++notified;
    return 0;
}
static u32 host_bar(void* self, int* out) { (void)self; *out = 0; return 0; }
static void* host_methods[] = {
    host_query, host_add, host_release, host_dc, host_release_dc,
    yes, yes, yes, yes, host_invalidate,                    // scroll bars, TxInvalidateRect
    nothing_to_do, yes, yes, yes, yes,                      // TxViewChange, caret, TxSetTimer
    nothing_to_do, nothing_to_do, nothing_to_do, nothing_to_do, nothing_to_do, // timer, scroll, capture, focus, cursor
    yes, yes, ok, ok, host_client,                          // coordinates, activation, TxGetClientRect
    host_inset, host_char, host_para, host_color, host_word, // ..., TxGetBackStyle: transparent
    host_length, host_word, host_password, host_accelerator, host_extent,
    ok, ok, host_bits, host_notify, missing,
    nothing_to_do, host_bar,
};
static object host = {host_methods};

static int services(handle richedit) {
    typedef u32 (*create_services)(void*, void*, void**);
    typedef u32 (*send)(void*, u32, u64, u64, long long*);
    typedef u32 (*draw)(void*, u32, int, void*, void*, handle, handle, const rect*, const rect*, const rect*,
                        void*, u32, int);
    typedef u32 (*natural)(void*, u32, handle, handle, void*, u32, const int*, int*, int*);
    create_services create = (create_services)GetProcAddress(richedit, "CreateTextServices");
    const guid* id = (const guid*)GetProcAddress(richedit, "IID_ITextServices");
    if (!create || !id) return 60;
    *(u32*)char_format = sizeof(char_format);
    *(u32*)(char_format + 4) = 0xe0000000 | 0x40000000; // CFM_FACE, CFM_SIZE, CFM_COLOR
    *(int*)(char_format + 12) = 200;
    *(u32*)(char_format + 20) = 0x0000ff;
    static const u16 face[] = L"Arial";
    for (int i = 0; i < 6; ++i) ((u16*)(char_format + 26))[i] = face[i];
    *(u32*)para_format = sizeof(para_format);

    object *unknown = 0, *control = 0;
    if (create(0, &host, (void**)&unknown) || !unknown) return 61;
    if (CALL(unknown, 0, query)(unknown, id, (void**)&control) || !control) return 62;
    if (CALL(control, 14, get)(control, (void*)L"windowless text")) return 63;
    u16* text = 0;
    if (CALL(control, 13, get)(control, &text) || !same(text, L"windowless text")) return 64;
    release(text);
    // Messages reach the control without a window, and edits of an active
    // control are reported to the host.
    if (CALL(control, 9, get)(control, &client)) return 77; // OnTxInPlaceActivate
    long long result = -1;
    if (CALL(control, 3, send)(control, SETSEL, 0, 10, &result)) return 65;
    invalidated = 0;
    if (CALL(control, 3, send)(control, 0x445, 0, 1, &result)) return 66; // EM_SETEVENTMASK, ENM_CHANGE
    if (CALL(control, 3, send)(control, 0xc2, 1, (u64)L"Hosted", &result)) return 67;
    if (!invalidated || !notified) return 68;
    if (CALL(control, 13, get)(control, &text) || !same(text, L"Hosted text")) return 69;
    release(text);

    // It draws where it is told to, in the format of the host.
    handle screen = GetDC(0), dc = CreateCompatibleDC(screen), bitmap = CreateCompatibleBitmap(screen, 200, 60);
    handle old = SelectObject(dc, bitmap);
    PatBlt(dc, 0, 0, 200, 60, 0xff0062);
    const rect bounds = {20, 10, 200, 60};
    if (CALL(control, 4, draw)(control, 1, 0, 0, 0, dc, 0, &bounds, 0, 0, 0, 0, 0)) return 70;
    int red = 0, outside = 0;
    for (int y = 0; y < 60; ++y) for (int x = 0; x < 200; ++x) {
        const u32 c = GetPixel(dc, x, y);
        if (c == 0xffffff) continue;
        if (x < 20 || y < 10) ++outside;
        else if ((c & 0xff) > 0xa0 && (c >> 16) < 0x80) ++red;
    }
    if (red < 20 || outside) return 71;
    int extent[2] = {5000, 1500}, width = 200, height = 0;
    if (CALL(control, 17, natural)(control, 1, screen, 0, 0, 1, extent, &width, &height)) return 72;
    if (height < 10 || height > 30) return 73;
    SelectObject(dc, old);
    DeleteObject(bitmap);
    DeleteDC(dc);
    ReleaseDC(0, screen);

    // The Text Object Model works without a window too.
    void* tom = 0;
    if (CALL(control, 0, query)(control, &document, &tom) || !tom) return 74;
    RELEASE(tom);
    RELEASE(control);
    if (RELEASE(unknown)) return 75;
    return unexpected ? 76 : 0;
}

int entry(void) {
    handle richedit = LoadLibraryW(W("riched20.dll")), automation = LoadLibraryW(W("oleaut32.dll"));
    if (!richedit || !automation) return 1;
    alloc = (bstr_alloc)GetProcAddress(automation, "SysAllocString");
    release = (bstr_free)GetProcAddress(automation, "SysFreeString");
    if (!alloc || !release) return 2;
    handle edit = CreateWindowExW(0, W("RichEdit20W"), W(""), 0x80000004, 0, 0, 300, 200, 0, 0, 0, 0);
    if (!edit) return 3;
    SendMessageW(edit, SETTEXT, 0, (u64)W("one two\r\nthree"));

    // One object identity behind every interface.
    object *ole = 0, *same_ole = 0, *doc = 0, *identity = 0, *other = 0;
    if (SendMessageW(edit, GETOLE, 0, (u64)&ole) != 1 || !ole) return 4;
    if (SendMessageW(edit, GETOLE, 0, (u64)&same_ole) != 1 || same_ole != ole) return 5;
    RELEASE(same_ole);
    if (CALL(ole, 0, query)(ole, &richole, (void**)&same_ole) || same_ole != ole) return 5;
    RELEASE(same_ole);
    if (CALL(ole, 0, query)(ole, &nothing, (void**)&other) != 0x80004002 || other) return 6;
    if (CALL(ole, 0, query)(ole, &document, (void**)&doc) || !doc) return 7;
    if (CALL(ole, 0, query)(ole, &iunknown, (void**)&identity) || CALL(doc, 0, query)(doc, &iunknown, (void**)&other) ||
        identity != other) return 8;
    RELEASE(identity);
    RELEASE(other);
    if (CALL(doc, 0, query)(doc, &idispatch, (void**)&other)) return 9;
    RELEASE(other);

    // Ranges: text, movement by unit and edits that ranges follow.
    typedef u32 (*make_range)(void*, int, int, void**);
    typedef u32 (*move)(void*, int, int, int*);
    void *first = 0, *second = 0;
    if (CALL(doc, 24, make_range)(doc, 0, 3, &first) || CALL(doc, 24, make_range)(doc, 4, 7, &second)) return 10;
    if (!text_is(first, L"one") || !text_is(second, L"two")) return 11;
    if (number(second, 14) != 4 || number(second, 16) != 7 || number(first, 22) != 14) return 12;
    if (CALL(first, 0, query)(first, &text_range, (void**)&other)) return 13;
    RELEASE(other);
    u16* text = alloc(L"seven");
    if (CALL(first, 8, get)(first, text)) return 14;
    release(text);
    if (!text_is(first, L"seven") || !text_is(second, L"two") || number(second, 14) != 6) return 15;
    int moved = 0;
    if (CALL(second, 24, put)(second, 0)) return 16;                                                        // tomEnd
    if (CALL(second, 35, move)(second, 4, 1, &moved) || moved != 1 || number(second, 14) != 10) return 16; // tomParagraph
    if (CALL(second, 25, move)(second, 2, 0, 0) || !text_is(second, L"three")) return 17;                  // tomWord

    // Fonts apply to the text of a range, or stand alone when duplicated.
    void *font = 0, *copy = 0;
    if (CALL(second, 18, get)(second, &font) || number(font, 20) != FALSE_) return 18;
    if (CALL(font, 21, put)(font, TRUE_) || number(font, 20) != TRUE_) return 19;
    if (CALL(font, 7, get)(font, &copy) || CALL(copy, 21, put)(copy, FALSE_)) return 20;
    if (number(copy, 20) != FALSE_ || number(font, 20) != TRUE_) return 21;
    RELEASE(copy);
    RELEASE(font);
    if (CALL(doc, 24, make_range)(doc, 0, 15, &copy) || CALL(copy, 18, get)(copy, &font) ||
        number(font, 20) != -9999999) return 22; // tomUndefined
    RELEASE(font);
    RELEASE(copy);

    // The selection follows the control, both ways.
    void* selection = 0;
    SendMessageW(edit, SETSEL, 0, 5);
    if (CALL(doc, 8, get)(doc, &selection) || !text_is(selection, L"seven")) return 23;
    if (CALL(second, 32, count)(second)) return 24;
    range chosen = {0, 0};
    SendMessageW(edit, 0x434, 0, (u64)&chosen); // EM_EXGETSEL
    if (chosen.first != 10 || chosen.last != 15 || number(selection, 14) != 10) return 25;

    // An embedded object is one character that undo brings back.
    reobject embedded = {sizeof(embedded), 7}, read = {sizeof(read)};
    embedded.cx = embedded.cy = 1000;
    embedded.aspect = 1;
    embedded.user = 55;
    void* site = 0;
    if (CALL(ole, 3, get)(ole, &site) || !site) return 26;
    embedded.site = site;
    if (CALL(ole, 4, count)(ole) || CALL(ole, 7, get)(ole, &embedded) || CALL(ole, 4, count)(ole) != 1) return 27;
    RELEASE(site);
    typedef u32 (*get_object)(void*, int, reobject*, u32);
    if (CALL(ole, 6, get_object)(ole, 0, &read, 7) || read.user != 55 || read.cx != 1000 || read.cp != 7) return 28;
    if (read.site) RELEASE(read.site);
    if (CALL(ole, 6, get_object)(ole, 1, &read, 0) != 0x80070057) return 29;
    if (CALL(first, 28, move)(first, 7, 8, 0) || number(first, 9) != 0xfffc) return 30;
    SendMessageW(edit, SETSEL, 7, 8);
    SendMessageW(edit, 0xc2, 1, (u64)L""); // EM_REPLACESEL
    if (CALL(ole, 4, count)(ole)) return 31;
    if (!SendMessageW(edit, UNDO, 0, 0) || CALL(ole, 4, count)(ole) != 1) return 32;

    // Interfaces outlive the control and say so.
    DestroyWindow(edit);
    int start = 0;
    if (CALL(first, 14, get)(first, &start) != 0x800401ff) return 33; // CO_E_RELEASED
    RELEASE(first);
    RELEASE(second);
    RELEASE(selection);
    RELEASE(doc);
    RELEASE(ole);

    const int status = services(richedit);
    if (status) return status;
    return PRINT("GUI RichEdit COM OK\n") ? 0 : 90;
}
