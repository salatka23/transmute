// Classic-mode theme queries, DWM attributes without composition, oleacc
// object references through WM_GETOBJECT, combo box and menu bar geometry,
// window animation, layered window updates, ANSI hooks and IME context
// associations.
#include "api.h"

typedef long long i64;

typedef u64 (*wndproc)(handle, u32, u64, u64);
typedef struct {
    u32 style; wndproc proc; int class_extra, window_extra;
    handle instance, icon, cursor, background; const u16 *menu, *name;
} window_class;
typedef struct { int left, top, right, bottom; } rect;
typedef struct { int x, y; } point;
typedef struct { u32 size; int width, height; u16 planes, depth; u32 compression, image_size; int xres, yres; u32 used, important; } bitmap_header;
typedef struct { u32 size; rect item, button; u32 state; handle combo, edit, list; } combo_info;
typedef struct { u32 size; rect bar; u32 pad; handle menu, window; u32 focus, tail; } menu_bar_info;
typedef struct { u32 data1; u16 data2, data3; u8 data4[8]; } guid;
typedef struct unknown unknown;
typedef struct {
    u32 (__stdcall *query)(unknown*, const guid*, void**);
    u32 (__stdcall *add_ref)(unknown*);
    u32 (__stdcall *release)(unknown*);
} unknown_vtbl;
struct unknown { const unknown_vtbl *vtbl; int refs; };
typedef struct { int height, width, escapement, orientation, weight; u8 italic, underline, strike, charset, precision, clip, quality, pitch; char face[32]; } log_font_a;
typedef struct { int height, width, escapement, orientation, weight; u8 italic, underline, strike, charset, precision, clip, quality, pitch; u16 face[32]; } log_font_w;

IMPORT u16 RegisterClassW(const window_class*);
IMPORT handle CreateWindowExW(u32, const u16*, const u16*, u32, int, int, int, int, handle, handle, handle, handle);
IMPORT u64 DefWindowProcW(handle, u32, u64, u64);
IMPORT int DestroyWindow(handle);
IMPORT int GetWindowRect(handle, rect*);
IMPORT int IsWindowVisible(handle);
IMPORT u32 GetSysColor(int);
IMPORT int GetComboBoxInfo(handle, combo_info*);
IMPORT int GetMenuBarInfo(handle, int, int, menu_bar_info*);
IMPORT int GetMenuItemRect(handle, handle, u32, rect*);
IMPORT handle CreateMenu(void);
IMPORT int AppendMenuW(handle, u32, u64, const u16*);
IMPORT int SetMenu(handle, handle);
IMPORT int AnimateWindow(handle, u32, u32);
IMPORT int UpdateLayeredWindow(handle, handle, const point*, const point*, handle, const point*, u32, const u32*, u32);
IMPORT handle GetDC(handle);
IMPORT int ReleaseDC(handle, handle);
IMPORT handle SetWindowsHookExA(int, void*, handle, u32);
IMPORT int UnhookWindowsHookEx(handle);
IMPORT handle LoadCursorFromFileW(const u16*);
IMPORT u32 GetThemeSysFont(handle, int, log_font_w*);
IMPORT u32 GetThemeSysColor(handle, int);
IMPORT u32 GetCurrentThemeName(u16*, int, u16*, int, u16*, int);
IMPORT int IsThemeBackgroundPartiallyTransparent(handle, int, int);
IMPORT int IsThemePartDefined(handle, int, int);
IMPORT u32 GetThemeInt(handle, int, int, int, int*);
IMPORT u32 GetThemeMargins(handle, handle, int, int, int, const rect*, int*);
IMPORT u32 DrawThemeText(handle, handle, int, int, const u16*, int, u32, u32, const rect*);
IMPORT u32 SetWindowThemeAttribute(handle, u32, const void*, u32);
IMPORT u32 DwmGetWindowAttribute(handle, u32, void*, u32);
IMPORT u32 DwmExtendFrameIntoClientArea(handle, const int*);
IMPORT u32 DwmEnableBlurBehindWindow(handle, const void*);
IMPORT int DwmDefWindowProc(handle, u32, u64, u64, u64*);
IMPORT i64 LresultFromObject(const guid*, u64, unknown*);
IMPORT u32 ObjectFromLresult(i64, const guid*, u64, void**);
IMPORT u32 AccessibleObjectFromWindow(handle, u32, const guid*, void**);
IMPORT u32 CreateStdAccessibleObject(handle, int, const guid*, void**);
IMPORT handle ImmGetContext(handle);
IMPORT int ImmReleaseContext(handle, handle);
IMPORT handle ImmAssociateContext(handle, handle);
IMPORT int ImmAssociateContextEx(handle, handle, u32);
IMPORT int ImmGetOpenStatus(handle);
IMPORT handle ImmGetDefaultIMEWnd(handle);
IMPORT int ImmSetCompositionFontA(handle, const log_font_a*);
IMPORT int ImmGetCompositionFontW(handle, log_font_w*);
typedef struct {
    u32 size, flags; handle instance; const u16 *template_name; handle icon; const u16 *title;
    void *dialog_proc; u64 param; void *callback; u32 *ref_parent; const u16 *header, *subtitle; handle context, header_bitmap;
    u64 extra; // application data copied with the page
} sheet_page;
IMPORT handle CreatePropertySheetPageW(const sheet_page*);
IMPORT int DestroyPropertySheetPage(handle);
IMPORT handle CreateCompatibleDC(handle);
IMPORT int DeleteDC(handle);
IMPORT handle CreateDIBSection(handle, const bitmap_header*, u32, void**, handle, u32);
IMPORT handle SelectObject(handle, handle);
IMPORT int DeleteObject(handle);
IMPORT u32 GetPixel(handle, int, int);
IMPORT int PatBlt(handle, int, int, int, int, u32);

#define E_HANDLE 0x80070006u
#define E_INVALIDARG 0x80070057u
#define E_NOTIMPL 0x80004001u
#define COMPOSITION_DISABLED 0x80263001u
#define WS_POPUP 0x80000000u
#define WS_VISIBLE 0x10000000u
#define WS_CHILD 0x40000000u

static const guid iid_unknown = {0, 0, 0, {0xc0, 0, 0, 0, 0, 0, 0, 0x46}};
static const guid iid_other = {0x618736e0, 0x3c3d, 0x11cf, {0x81, 0x0c, 0, 0xaa, 0, 0x38, 0x9b, 0x71}};

static u32 __stdcall query(unknown *self, const guid *iid, void **out) {
    if (iid->data1 != 0 && iid->data1 != 0x618736e0) { *out = 0; return 0x80004002u; }
    *out = self;
    ++self->refs;
    return 0;
}
static u32 __stdcall add_ref(unknown *self) { return (u32)++self->refs; }
static u32 __stdcall release(unknown *self) { return (u32)--self->refs; }
static const unknown_vtbl vtbl = {query, add_ref, release};
static unknown object = {&vtbl, 1};

static u64 __stdcall serving_proc(handle w, u32 m, u64 wp, u64 lp) {
    if (m == 0x3d && (int)lp == -4) return (u64)LresultFromObject(&iid_other, wp, &object); // WM_GETOBJECT, OBJID_CLIENT
    return DefWindowProcW(w, m, wp, lp);
}
static int page_adds, page_releases;
static u64 page_extra;
static u32 __stdcall page_callback(handle w, u32 message, sheet_page *page) {
    (void)w;
    if (message == 0) { ++page_adds; page_extra = page->extra; }
    if (message == 1) ++page_releases;
    return 1;
}
static int hooked;
static u64 __stdcall hook(int code, u64 wp, u64 lp) { (void)code; (void)wp; (void)lp; ++hooked; return 0; }

static const u16 serving_class[] = {'S', 'e', 'r', 'v', 'e', 0};
static const u16 combo_class[] = {'C', 'o', 'm', 'b', 'o', 'B', 'o', 'x', 0};
static const u16 file_name[] = {'a', '.', 'c', 'u', 'r', 0};
static const u16 file_item[] = {'F', 'i', 'l', 'e', 0};

int entry(void) {
    // Without a visual style every theme handle is invalid and the
    // system values stand in.
    log_font_w font;
    if (GetThemeSysFont(0, 801, &font) != 0 || font.height == 0 || !font.face[0]) return 1;
    if (GetThemeSysFont(0, 5, &font) != E_INVALIDARG || GetThemeSysFont((handle)1, 801, &font) != E_HANDLE) return 2;
    if (GetThemeSysColor(0, 5) != GetSysColor(5)) return 3;
    u16 theme_name[64] = {'x'};
    if ((int)GetCurrentThemeName(theme_name, 64, 0, 0, 0, 0) >= 0 || theme_name[0]) return 4;
    int value = 7, margins[4];
    if (IsThemeBackgroundPartiallyTransparent(0, 1, 1) || IsThemePartDefined(0, 1, 1) ||
        GetThemeInt(0, 1, 1, 1, &value) != E_HANDLE || GetThemeMargins(0, 0, 1, 1, 1, 0, margins) != E_HANDLE ||
        DrawThemeText(0, 0, 1, 1, file_item, -1, 0, 0, 0) != E_HANDLE) return 5;

    window_class wc = {0, serving_proc, 0, 0, 0, 0, 0, 0, 0, serving_class};
    if (!RegisterClassW(&wc)) return 6;
    handle win = CreateWindowExW(0, serving_class, serving_class, WS_POPUP, 10, 20, 200, 100, 0, 0, 0, 0);
    if (!win) return 7;
    const u32 options[2] = {3, 3};
    if (SetWindowThemeAttribute(win, 1, options, 8) != 0 || SetWindowThemeAttribute(win, 1, options, 4) != E_INVALIDARG ||
        SetWindowThemeAttribute((handle)0x1234, 1, options, 8) != E_HANDLE) return 8;

    // DWM: no composition, but frame bounds and cloaking are answered.
    rect bounds, window_rect;
    u32 flag = 9;
    if (DwmGetWindowAttribute(win, 9, &bounds, sizeof(bounds)) != 0 || !GetWindowRect(win, &window_rect) ||
        bounds.left != window_rect.left || bounds.bottom != window_rect.bottom) return 9;
    if (DwmGetWindowAttribute(win, 14, &flag, 4) != 0 || flag != 0 || DwmGetWindowAttribute(win, 9, &bounds, 8) != E_INVALIDARG) return 10;
    const int frame[4] = {1, 1, 1, 1};
    if (DwmExtendFrameIntoClientArea(win, frame) != COMPOSITION_DISABLED || DwmEnableBlurBehindWindow(win, 0) != E_INVALIDARG) return 11;
    u64 answer = 5;
    if (DwmDefWindowProc(win, 0x84, 0, 0, &answer) || answer != 0) return 12;

    // oleacc: the window serves its object through WM_GETOBJECT.
    void *found = 0;
    if (AccessibleObjectFromWindow(win, (u32)-4, &iid_unknown, &found) != 0 || found != &object || object.refs != 2) return 13;
    release(&object);
    i64 reference = LresultFromObject(&iid_unknown, 0, &object);
    if (reference <= 0 || object.refs != 2) return 14;
    if (ObjectFromLresult(reference, &iid_other, 0, &found) != 0 || found != &object || object.refs != 2) return 15;
    if (ObjectFromLresult(reference, &iid_unknown, 0, &found) != E_INVALIDARG || found) return 16;
    release(&object);
    if (LresultFromObject(&(guid){1, 2, 3, {0}}, 0, &object) != (i64)(int)0x80004002u || object.refs != 1) return 17;
    handle combo = CreateWindowExW(0, combo_class, 0, WS_CHILD | WS_VISIBLE | 2, 0, 0, 120, 200, win, (handle)5, 0, 0);
    if (!combo) return 18;
    if (AccessibleObjectFromWindow(combo, (u32)-4, &iid_unknown, &found) != E_NOTIMPL || found) return 19;
    found = (void*)1;
    if (CreateStdAccessibleObject(win, -4, &iid_unknown, &found) != E_NOTIMPL || found) return 20;

    // Combo boxes describe their parts.
    combo_info info = {sizeof(info)};
    if (!GetComboBoxInfo(combo, &info) || info.combo != combo || !info.edit || info.edit == combo || !info.list ||
        info.button.right <= info.button.left || info.item.right <= info.item.left) return 21;
    handle listing = CreateWindowExW(0, combo_class, 0, WS_CHILD | WS_VISIBLE | 3, 0, 30, 120, 200, win, (handle)6, 0, 0);
    combo_info listing_info = {sizeof(listing_info)};
    if (!GetComboBoxInfo(listing, &listing_info) || listing_info.edit != listing) return 22;
    info.size = 8;
    if (GetComboBoxInfo(combo, &info) || GetComboBoxInfo(win, &listing_info)) return 23;

    // Menu bars and their items have no drawn area offscreen.
    menu_bar_info bar = {sizeof(bar)};
    if (GetMenuBarInfo(win, -3, 0, &bar)) return 24;
    handle menu = CreateMenu();
    AppendMenuW(menu, 0, 100, file_item);
    if (!SetMenu(win, menu) || !GetMenuBarInfo(win, -3, 0, &bar) || bar.menu != menu || GetMenuBarInfo(win, -3, 4, &bar)) return 25;
    rect item;
    if (!GetMenuItemRect(win, menu, 0, &item) || GetMenuItemRect(win, menu, 3, &item)) return 26;

    // AnimateWindow reaches the final state and refuses no-op requests.
    if (IsWindowVisible(win) || !AnimateWindow(win, 100, 0x20000 | 0x80000) || !IsWindowVisible(win)) return 27;
    if (AnimateWindow(win, 100, 0x80000) || AnimateWindow(win, 100, 0x80000 | 0x10)) return 28;
    if (!AnimateWindow(win, 100, 0x10000 | 0x40000 | 4) || IsWindowVisible(win)) return 29;

    // A layered window shows the bitmap given to UpdateLayeredWindow.
    handle layered = CreateWindowExW(0x80000, serving_class, 0, WS_POPUP | WS_VISIBLE, 0, 0, 10, 10, 0, 0, 0, 0);
    bitmap_header header = {sizeof(header), 20, -20, 1, 32, 0, 0, 0, 0, 0, 0};
    void *bits;
    handle source = CreateCompatibleDC(0), picture = CreateDIBSection(0, &header, 0, &bits, 0, 0);
    handle old = SelectObject(source, picture);
    PatBlt(source, 0, 0, 20, 20, 0x00ff0062);
    for (int i = 0; i < 400; ++i) ((u32*)bits)[i] = 0xff00ff00; // opaque green
    const point place = {5, 6}, size = {20, 20}, origin = {0, 0};
    const u32 blend = 0x01ff0000; // AC_SRC_OVER, opacity 255, AC_SRC_ALPHA
    if (!UpdateLayeredWindow(layered, 0, &place, &size, source, &origin, 0, &blend, 2)) return 30;
    if (!GetWindowRect(layered, &window_rect) || window_rect.left != 5 || window_rect.top != 6 || window_rect.right != 25 ||
        window_rect.bottom != 26) return 31;
    handle window_dc = GetDC(layered);
    if (GetPixel(window_dc, 3, 3) != 0x00ff00) return 32;
    ReleaseDC(layered, window_dc);
    if (UpdateLayeredWindow(win, 0, &place, &size, source, &origin, 0, &blend, 2)) return 33;
    SelectObject(source, old);

    // ANSI hooks observe sent messages like the wide form.
    handle h = SetWindowsHookExA(4, hook, 0, GetCurrentThreadId());
    if (!h) return 34;
    GetComboBoxInfo(combo, &(combo_info){sizeof(combo_info)});
    if (!hooked || !UnhookWindowsHookEx(h)) return 35;
    if (LoadCursorFromFileW(file_name)) return 36; // guest files are never loaded

    // IME contexts: disabling a window's association and restoring it.
    handle context = ImmGetContext(win);
    if (!context || !ImmReleaseContext(win, context)) return 37;
    if (ImmAssociateContext(win, 0) != context || ImmGetContext(win)) return 38;
    if (ImmAssociateContext(win, context) != 0) return 39;
    if (!ImmAssociateContextEx(win, 0, 1) || ImmGetContext(combo) || !ImmAssociateContextEx(win, 0, 0x10 | 1)) return 40;
    handle again = ImmGetContext(combo);
    if (again != context || ImmGetOpenStatus(again) || ImmGetDefaultIMEWnd(win)) return 41;
    log_font_a narrow = {-16, 0, 0, 0, 700, 0, 0, 0, 0, 0, 0, 0, 0, {'A', 'r', 'i', 'a', 'l', 0}};
    log_font_w wide_font;
    if (!ImmSetCompositionFontA(again, &narrow) || !ImmGetCompositionFontW(again, &wide_font) || wide_font.weight != 700 ||
        wide_font.face[0] != 'A' || wide_font.face[4] != 'l' || wide_font.face[5]) return 42;
    ImmReleaseContext(combo, again);

    // Property sheet pages are copies that keep their application data.
    u32 parent_refs = 0;
    sheet_page sheet = {sizeof(sheet), 0x80 | 0x40, 0, file_item, 0, 0, 0, 7, page_callback, &parent_refs, 0, 0, 0, 0, 0x1234};
    handle page = CreatePropertySheetPageW(&sheet);
    if (!page || page == (handle)&sheet || page_adds != 1 || page_extra != 0x1234 || parent_refs != 1) return 45;
    sheet.extra = 9;
    if (((sheet_page*)page)->extra != 0x1234 || ((sheet_page*)page)->param != 7) return 46;
    if (!DestroyPropertySheetPage(page) || page_releases != 1 || parent_refs != 0 || DestroyPropertySheetPage(page)) return 47;
    sheet.size = 40;
    if (CreatePropertySheetPageW(&sheet)) return 48;

    DeleteObject(picture);
    DeleteDC(source);
    if (!DestroyWindow(layered) || !DestroyWindow(win)) return 43;
    return PRINT("GUI theme, DWM, oleacc and frames OK\n") ? 0 : 44;
}
